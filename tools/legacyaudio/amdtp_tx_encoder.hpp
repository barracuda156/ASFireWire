// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// amdtp_tx_encoder.hpp -- blocking-mode AMDTP/AM824 slot encoder for
// tools/legacyaudio (M2.5). Content side of the seam: writes fully framed
// CIP payloads (header + samples) into the buffers NuDclTxRing exposes; knows
// nothing about DCLs, channels or DMA.
//
// M2.6 moved sample generation out: the encoder pulls frames from an
// ISampleSource (sample_source.hpp) -- the M2.5 tone, a file-fed FIFO, and in
// M2.8 the CoreAudio daemon's ring, all interchangeable. Whatever the source
// cannot supply is emitted as AM824 silence, never as a stall or a short
// packet, which is exactly what Linux does when no PCM substream is running
// (write_pcm_silence, amdtp-am824.c:209-220,362).
//
// Composes ASFW's shared IEC61883/AM824 primitives (CipHeaderBuilder,
// DbcCounter, SytFormatter, AM824Encoder) -- the same ones the dext's
// packetizer builds on -- plus a faithful port of Linux's SYT sequence
// machine. ONE machine instance yields both the build-time data/empty
// pattern (per-slot payload sizes handed to the ring) and the runtime
// headers, so the two can never drift apart (BUILD_PLAN.md M2.5 decision 4).
//
// Wire truth cross-validated with references/linux-sound-firewire-stack/
// amdtp-stream.c (calculate_syt_offset :410-446, initial_state :1746-1757,
// pool_blocking_data_blocks, compute_syt :1004-1013, transfer delay
// :29,288-292) and amdtp-am824.c (AM824 CIP config).

#pragma once

#include "sample_source.hpp"

#include "../../ASFWDriver/Audio/Wire/IEC61883/CipHeader.hpp"
#include "../../ASFWDriver/Audio/Wire/IEC61883/DbcCounter.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace legacyaudio {

constexpr uint32_t kTicksPerCycle = 3072;
constexpr uint32_t kTicksPerSecond = 3072u * 8000u; // 24.576 MHz
constexpr uint32_t kSytNoInfo = 0xFFFF;
constexpr uint32_t kCipHeaderBytes = 8;

/// Faithful port of Linux calculate_syt_offset (amdtp-stream.c:410-446) with
/// the initial state from amdtp_stream_start (:1746-1757,1768-1771). One step
/// per isochronous cycle; a step whose offset is NO_INFO is an empty cycle
/// (blocking mode: pool_blocking_data_blocks -- data iff offset valid, and a
/// data packet always carries exactly SYT_INTERVAL frames).
class SytSequence {
  public:
    /// wireRateHz: 48000, 44100, 96000 or 88200 -- the AMDTP *wire* rates
    /// (dual-wire PCM rates arrive here already halved). Ticks per data
    /// packet at 96k/SYT16 equal 48k/SYT8 (4096) and at 88.2k/SYT16 equal
    /// 44.1k/SYT8 (~4458.05), so the two proven machines serve all four:
    /// M2.7 adds mappings, not mechanisms.
    [[nodiscard]] bool Configure(uint32_t wireRateHz);
    void Reset();

    /// Advance one cycle. Returns true when this cycle carries a data packet
    /// and sets *outSytOffset (0..3071); returns false on an empty cycle.
    bool Next(uint32_t* outSytOffset);

    /// True when the machine is exactly at its post-Reset() state -- the
    /// ring-closure check: after ringSlots steps this must hold or a baked
    /// ring of that length would drift.
    [[nodiscard]] bool AtInitialState() const;

  private:
    bool base44100_{false};
    uint32_t last_{kTicksPerCycle};
    uint32_t state_{0};
    uint32_t initialState_{0};
};

struct EncoderConfig {
    uint32_t rateHz{48000};  ///< PCM rate: 44100/48000/88200/96000/176400/192000
    uint32_t pcmChannels{2}; ///< from the device's RX_NUMBER_AUDIO
    uint32_t midiPorts{0};   ///< from RX_NUMBER_MIDI (INT202: expected 0)
    uint8_t sid{0};          ///< CIP source ID = local node number (0..62)
};

/// Widest stream this encoder will pull for in one packet, per channel: up to
/// 32 PCM frames (SYT_INTERVAL 16 x 2 dual-wire frames per block) of at most
/// 32 channels. Fixed so the hot path's staging buffer is a member, not an
/// allocation.
constexpr uint32_t kMaxPcmChannels = 32;
constexpr uint32_t kMaxFramesPerPacket = 32;

/// Blocking-mode AM824 encoder: SYT_INTERVAL data blocks per data packet
/// (8 at 1x rates, 16 at 2x/4x), CIP-only empty packets, MBLA sample
/// quadlets, one MIDI quadlet per data block when midiPorts > 0 (no-data
/// label 0x80). Above 96 kHz the DICE dual-wire quirk applies
/// (dice-stream.c:163-195): the wire runs at half the PCM rate with two
/// PCM frames per data block, channel-major pairs -- derived internally
/// from EncoderConfig::rateHz.
class AmdtpTxEncoder {
  public:
    AmdtpTxEncoder();

    [[nodiscard]] bool Configure(const EncoderConfig& config, std::string& error);

    /// Binds the PCM source. nullptr means silence, which is the deliberate
    /// state during prefill and the sync lap: the file must start where the
    /// device starts listening, not one ring lap earlier (BUILD_PLAN.md M2.6
    /// decision 7). Safe to call while the RT filler runs -- the pointer is
    /// atomic and read once per packet.
    [[nodiscard]] bool SetSource(ISampleSource* source, std::string& error);

    /// Data blocks per data packet on the wire: 8 (1x) or 16 (2x, and 4x via
    /// dual-wire -- SYT_INTERVAL 32 never appears on a DICE wire).
    [[nodiscard]] uint32_t SytInterval() const { return sytInterval_; }
    /// AMDTP wire rate: the PCM rate, halved above 96 kHz (dual-wire).
    [[nodiscard]] uint32_t WireRateHz() const { return wireRateHz_; }
    /// True above 96 kHz: two PCM frames per data block (DICE quirk).
    [[nodiscard]] bool DualWire() const { return dualWire_; }
    /// PCM frames pulled from the source per data packet.
    [[nodiscard]] uint32_t FramesPerPacket() const { return framesPerPacket_; }
    /// Quadlets per data block: pcm channels (x2 under dual-wire) +
    /// ceil(midiPorts/8).
    [[nodiscard]] uint32_t DataBlockQuadlets() const { return dbs_; }
    [[nodiscard]] uint32_t DataPacketBytes() const {
        return kCipHeaderBytes + dbs_ * 4u * SytInterval();
    }
    [[nodiscard]] uint32_t EmptyPacketBytes() const { return kCipHeaderBytes; }

    /// Build-time: per-slot payload sizes for a ring of `ringSlots` cycles,
    /// from a throwaway copy of the SYT machine. Fails unless the machine
    /// returns to its initial state after exactly ringSlots steps (the ring
    /// would not be seamless otherwise) -- 64 works for the 48k family
    /// (16 cadence periods), 640 for the 44.1k family (one period).
    [[nodiscard]] bool BuildSlotPattern(uint32_t ringSlots,
                                        std::vector<uint32_t>& outSlotBytes,
                                        std::string& error) const;

    /// Reset the runtime stream state (SYT machine, DBC). Does not touch the
    /// source: whatever is bound keeps its own position.
    void ResetStream();

    /// Hot path (RT thread; no allocation, no locks). Encode the next cycle
    /// into `payload`. `absCycle` is the 13-bit bus cycle this slot will
    /// transmit in, or kCycleUnknown before the stamp lock (data packets then
    /// carry SYT_NO_INFO -- only ever transmitted while the device is not
    /// yet enabled, BUILD_PLAN.md M2.5 decision 5). Returns the payload byte
    /// count, which the caller MUST check against the slot's baked size --
    /// a mismatch means encoder/ring drift and is fatal by design.
    uint32_t EncodeNextCycle(uint8_t* payload, uint32_t absCycle);

    /// Hot path, explicit-cadence variant (M2.8-C, BUILD_PLAN.md "M2.8 plan"
    /// decision 3): the caller decides whether this cycle carries data and
    /// at which SYT offset (ticks relative to the transmit cycle, before the
    /// transfer delay -- Linux's seq_desc.syt_offset, replayed from the
    /// device's own TX stream), bypassing the internal SYT machine. The DBC
    /// counter and the source pull behave exactly as in EncodeNextCycle.
    /// `absCycle == kCycleUnknown` yields SYT_NO_INFO on data packets.
    uint32_t EncodeCycleExplicit(uint8_t* payload, uint32_t absCycle, bool carriesData,
                                 uint32_t sytOffset);

    /// Blocking-mode transfer delay in ticks (amdtp-stream.c:29,288-292),
    /// the constant both compute_syt and compute_syt_offset fold in. The
    /// replay cache rebases received SYTs with the same value (decision 3).
    [[nodiscard]] uint32_t TransferDelayTicks() const { return transferDelayTicks_; }

    static constexpr uint32_t kCycleUnknown = 0xFFFFFFFFu;

  private:
    /// Pull one packet's worth of frames from the bound source (silence for
    /// whatever it cannot supply) and write them as AM824 quadlets.
    void WriteFrames(uint8_t* dest);

    EncoderConfig config_{};
    uint32_t dbs_{0};
    uint32_t transferDelayTicks_{0};
    uint32_t wireRateHz_{0};
    uint32_t sytInterval_{8};
    uint32_t framesPerPacket_{8};
    bool dualWire_{false};
    ASFW::Protocols::Audio::IEC61883::CipHeaderBuilder cip_{};
    ASFW::Protocols::Audio::IEC61883::DbcCounter dbc_{};
    SytSequence syt_{};
    std::atomic<ISampleSource*> source_{nullptr};
    int32_t pullBuffer_[kMaxFramesPerPacket * kMaxPcmChannels]{}; ///< hot path staging
};

} // namespace legacyaudio
