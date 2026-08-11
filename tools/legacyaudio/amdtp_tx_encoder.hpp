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
    /// rateHz: 48000 or 44100 (the two milestone rates; SYT_INTERVAL 8).
    [[nodiscard]] bool Configure(uint32_t rateHz);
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
    uint32_t rateHz{48000};  ///< 48000 or 44100
    uint32_t pcmChannels{2}; ///< from the device's RX_NUMBER_AUDIO
    uint32_t midiPorts{0};   ///< from RX_NUMBER_MIDI (INT202: expected 0)
    uint8_t sid{0};          ///< CIP source ID = local node number (0..62)
};

/// Widest stream this encoder will pull for in one packet: SYT_INTERVAL frames
/// of at most 32 channels. Fixed so the hot path's staging buffer is a member,
/// not an allocation.
constexpr uint32_t kMaxPcmChannels = 32;

/// Blocking-mode AM824 encoder: 8-frame data packets (SYT_INTERVAL at both
/// milestone rates), CIP-only empty packets, MBLA sample quadlets, one MIDI
/// quadlet per data block when midiPorts > 0 (no-data label 0x80).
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

    [[nodiscard]] uint32_t SytInterval() const { return 8; }
    /// Quadlets per data block: pcm channels + ceil(midiPorts/8).
    [[nodiscard]] uint32_t DataBlockQuadlets() const { return dbs_; }
    [[nodiscard]] uint32_t DataPacketBytes() const {
        return kCipHeaderBytes + dbs_ * 4u * SytInterval();
    }
    [[nodiscard]] uint32_t EmptyPacketBytes() const { return kCipHeaderBytes; }

    /// Build-time: per-slot payload sizes for a ring of `ringSlots` cycles,
    /// from a throwaway copy of the SYT machine. Fails unless the machine
    /// returns to its initial state after exactly ringSlots steps (the ring
    /// would not be seamless otherwise) -- 64 works at 48 kHz (16 cadence
    /// periods), 640 at 44.1 kHz (one period).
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

    static constexpr uint32_t kCycleUnknown = 0xFFFFFFFFu;

  private:
    /// Pull one packet's worth of frames from the bound source (silence for
    /// whatever it cannot supply) and write them as AM824 quadlets.
    void WriteFrames(uint8_t* dest);

    EncoderConfig config_{};
    uint32_t dbs_{0};
    uint32_t transferDelayTicks_{0};
    ASFW::Protocols::Audio::IEC61883::CipHeaderBuilder cip_{};
    ASFW::Protocols::Audio::IEC61883::DbcCounter dbc_{};
    SytSequence syt_{};
    std::atomic<ISampleSource*> source_{nullptr};
    int32_t pullBuffer_[8 * kMaxPcmChannels]{}; ///< SYT_INTERVAL frames, hot path
};

} // namespace legacyaudio
