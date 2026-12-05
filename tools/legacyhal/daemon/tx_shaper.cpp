// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "tx_shaper.hpp"

#include "clock_dll.hpp"

namespace asfwhal {
namespace {

class RingReshaper : public ISlotReshaper {
  public:
    explicit RingReshaper(ASFW::Isoch::Legacy::NuDclTxRing& ring) : ring_(ring) {}
    bool SetSlotBytes(uint32_t index, uint32_t bytes) override {
        return ring_.SetSlotBytes(index, bytes);
    }
    bool CommitSlots(const uint32_t* indices, uint32_t count, std::string& error) override {
        return ring_.CommitSlots(indices, count, error);
    }

  private:
    ASFW::Isoch::Legacy::NuDclTxRing& ring_;
};

} // namespace

TxShaper::TxShaper() { clock_.Configure(8192); }

void TxShaper::Configure(ReplayPlanner* planner, const ShmOutputSource* source,
                         uint32_t transferDelayTicks, uint32_t framesPerPacket) {
    planner_ = planner;
    source_ = source;
    transferDelayTicks_ = transferDelayTicks;
    framesPerPacket_ = framesPerPacket;
}

void TxShaper::SegmentStart(ASFW::Isoch::Legacy::NuDclTxRing& ring,
                            const std::vector<uint32_t>& bakedBytes, uint32_t /*dataBytes*/,
                            uint32_t /*emptyBytes*/) {
    ringSlots_ = ring.RingSlots();
    lastCursor_ = -1;
    clock_.Reset();
    planner_->SegmentStart(bakedBytes);
    ring_ = &ring;
    __atomic_store_n(&refills_, 0u, __ATOMIC_RELAXED);
    refillsSeen_ = 0;
    refillsTotal_ = 0;
    // 5 ms period: a lap is 80 ms and the planner leads by half of it.
    thread_ = std::make_unique<dclprobe::TimeConstraintThread>(timebase_, 5000000ull, 500000ull,
                                                               5000000ull);
    if (!thread_->Start(&TxShaper::ServiceTick, this)) {
        thread_.reset(); // Service() falls back to the caller's thread
    }
}

bool TxShaper::ServiceTick(void* context, uint64_t /*nowAbs*/, uint64_t /*deadlineAbs*/) {
    auto* self = static_cast<TxShaper*>(context);
    RingReshaper reshaper(*self->ring_);
    const uint32_t now = __atomic_load_n(&self->refills_, __ATOMIC_RELAXED);
    self->refillsTotal_ += static_cast<uint32_t>(now - self->refillsSeen_);
    self->refillsSeen_ = now;
    self->planner_->Service(reshaper, self->refillsTotal_);
    return true;
}

bool TxShaper::NextCycle(uint32_t slot, uint32_t /*absCycle*/, uint32_t* outSytOffset) {
    return planner_->NextCycle(slot, outSytOffset);
}

void TxShaper::Encoded(uint32_t slot, uint32_t absCycle, uint32_t stamp, bool carriesData,
                       uint32_t sytOffset) {
    planner_->Encoded(slot, carriesData);
    if (absCycle != legacyaudio::AmdtpTxEncoder::kCycleUnknown) {
        __atomic_store_n(&refills_, __atomic_load_n(&refills_, __ATOMIC_RELAXED) + 1u,
                         __ATOMIC_RELAXED);
    }
    if (!carriesData || absCycle == legacyaudio::AmdtpTxEncoder::kCycleUnknown ||
        source_ == nullptr) {
        return;
    }
    // Only once the source is bound (its cursor moves): before GLOBAL_ENABLE
    // the encoder pulls silence and no frame of the HAL's domain is in flight.
    const int64_t cursor = source_->Cursor();
    if (cursor == lastCursor_) {
        return;
    }
    lastCursor_ = cursor;
    // Presentation = (cycle just transmitted + ring lap) * 3072 + syt offset
    // + transfer delay (compute_syt, amdtp-stream.c:1004-1013, unfolded to
    // ticks), modulo the stamp's 8 s wrap; the run loop extends it.
    const uint64_t present = static_cast<uint64_t>(StampToTicks(stamp)) +
                             static_cast<uint64_t>(ringSlots_) * kTicksPerCycle + sytOffset +
                             transferDelayTicks_;
    TxClockSample s;
    s.frame = cursor - static_cast<int64_t>(framesPerPacket_);
    s.presentTicksMod8 = static_cast<uint32_t>(present % kStampModulusTicks);
    (void)clock_.Push(s);
}

void TxShaper::Service(ASFW::Isoch::Legacy::NuDclTxRing& ring, uint32_t /*fillerCursor*/,
                       uint32_t fillerRefills) {
    if (thread_) {
        return; // the service thread owns the planner
    }
    RingReshaper reshaper(ring);
    planner_->Service(reshaper, fillerRefills);
}

void TxShaper::SegmentStop() {
    if (thread_) {
        thread_->RequestStop();
        thread_->Join();
        thread_.reset();
    }
    ring_ = nullptr;
    planner_->SegmentStop();
}

} // namespace asfwhal
