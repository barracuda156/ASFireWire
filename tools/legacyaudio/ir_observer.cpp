// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// ir_observer.cpp -- see ir_observer.hpp. CIP layout cross-validated against
// ASFWDriver/Audio/Wire/IEC61883/CipHeader.cpp (the builder this tool
// transmits with) and Linux amdtp-stream.c's parse macros; the host check
// round-trips through the builder.

#include "ir_observer.hpp"

namespace legacyaudio {
namespace {

constexpr uint32_t ReadBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

constexpr uint32_t kCipHeaderBytes = 8;

} // namespace

IIrSink::~IIrSink() {}

bool ParseCip(const uint8_t* payload, uint32_t payloadBytes, CipView& out) {
    if (payload == nullptr || payloadBytes < kCipHeaderBytes) {
        return false;
    }
    const uint32_t q0 = ReadBe32(payload);
    const uint32_t q1 = ReadBe32(payload + 4);
    if ((q0 >> 30) != 0x0u || (q1 >> 30) != 0x2u) {
        return false; // not a two-quadlet CIP header (EOH pattern 00 / 10)
    }
    out.sid = static_cast<uint8_t>((q0 >> 24) & 0x3Fu);
    out.dbs = static_cast<uint8_t>((q0 >> 16) & 0xFFu);
    out.fn = static_cast<uint8_t>((q0 >> 14) & 0x3u);
    out.qpc = static_cast<uint8_t>((q0 >> 11) & 0x7u);
    out.sph = ((q0 >> 10) & 0x1u) != 0;
    out.dbc = static_cast<uint8_t>(q0 & 0xFFu);
    out.fmt = static_cast<uint8_t>((q1 >> 24) & 0x3Fu);
    out.fdf = static_cast<uint8_t>((q1 >> 16) & 0xFFu);
    out.syt = static_cast<uint16_t>(q1 & 0xFFFFu);

    const uint32_t bodyBytes = payloadBytes - kCipHeaderBytes;
    if (bodyBytes == 0) {
        out.dataBlocks = 0;
        return true;
    }
    if (out.dbs == 0) {
        return false; // a nonempty body needs a block size
    }
    const uint32_t blockBytes = static_cast<uint32_t>(out.dbs) * 4u;
    if ((bodyBytes % blockBytes) != 0) {
        return false; // body is not a whole number of data blocks
    }
    out.dataBlocks = bodyBytes / blockBytes;
    return true;
}

void IrObserver::Configure(uint32_t expectedChannel, uint32_t expectedDbs) {
    expectedChannel_ = expectedChannel;
    expectedDbs_ = expectedDbs;
}

void IrObserver::BeginSegment() {
    haveLastData_ = false;
    lastDataDbc_ = 0;
    lastDataBlocks_ = 0;
    tickConsumed_ = 0;
}

void IrObserver::ConsumeSlot(const uint8_t* slotData, uint32_t capacityBytes,
                             uint32_t stamp) {
    if (slotData == nullptr) {
        return;
    }
    packets_ = packets_ + 1;
    tickConsumed_ += 1;

    // Captured isoch header quadlet: HOST byte order (the kernel swaps it;
    // UniversalReceiver.cpp:1009 precedent). memcpy keeps the aliasing legal
    // and inlines to one aligned load (the slot base is 16-byte aligned).
    uint32_t header = 0;
    __builtin_memcpy(&header, slotData, sizeof(header));
    const IsochHeaderView isoch = ParseIsochHeader(header);

    if (expectedChannel_ != 0xFFFFFFFFu && isoch.channel != expectedChannel_) {
        wrongChannel_ = wrongChannel_ + 1;
    }
    if (isoch.dataLengthBytes > capacityBytes) {
        // Truncated by the ring's buffer: header says more than the slot
        // holds; never parse the bytes.
        oversized_ = oversized_ + 1;
        badPackets_ = badPackets_ + 1;
        return;
    }

    CipView cip{};
    if (!ParseCip(slotData + 4, isoch.dataLengthBytes, cip)) {
        badPackets_ = badPackets_ + 1;
        return;
    }

    if (cip.dataBlocks == 0) {
        emptyPackets_ = emptyPackets_ + 1;
        // No DBC continuity claim on empty packets: devices differ on
        // whether a no-data DBC repeats or pre-increments (Linux models
        // this per-device via CIP_EMPTY_* flags) -- B1 observes only.
    } else {
        dataPackets_ = dataPackets_ + 1;
        if (expectedDbs_ != 0 && cip.dbs != expectedDbs_) {
            wrongDbs_ = wrongDbs_ + 1;
        }
        if (cip.syt == kIrSytNoInfo) {
            sytNoInfo_ = sytNoInfo_ + 1;
        } else {
            sytValid_ = sytValid_ + 1;
        }
        if (haveLastData_) {
            const uint8_t expected =
                static_cast<uint8_t>((lastDataDbc_ + lastDataBlocks_) & 0xFFu);
            if (cip.dbc != expected) {
                dbcBreaks_ = dbcBreaks_ + 1;
            }
        }
        haveLastData_ = true;
        lastDataDbc_ = cip.dbc;
        lastDataBlocks_ = cip.dataBlocks;
        blocksAccum_ = blocksAccum_ + cip.dataBlocks;
    }

    IrRecent& r = recent_[recentTotal_ % kIrRecentEntries];
    r.stamp = stamp;
    r.syt = cip.syt;
    r.dbc = cip.dbc;
    r.fdf = cip.fdf;
    r.lengthBytes = static_cast<uint16_t>(isoch.dataLengthBytes);
    r.blocks = static_cast<uint16_t>(cip.dataBlocks);
    recentTotal_ += 1;
}

} // namespace legacyaudio
