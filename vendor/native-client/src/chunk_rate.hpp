#pragma once
#include <algorithm>
#include <cstdint>

namespace mc::live {
// Connection thread only. P4's half-chunk controller uses successful ingest
// times (including publication wait), never packet arrival intervals.
class ChunkRate {
    uint32_t sum_ = 0;
    uint16_t count_ = 0;
    uint8_t halves_ = 4, credit_ = 0;
    bool ready_ = false, invalid_ = false, stalled_ = false, busy_ = false;

  public:
    static constexpr int limit = 1024;
    int count() const { return count_; }

    // Scene rejects overflow before publishing a column.
    void observe(unsigned us, unsigned wait) {
        ++count_;
        invalid_ |= !us || wait > us;
        stalled_ |= us >= 30000 || wait >= 8000;
        busy_ |= wait >= 2000;
        sum_ += std::min(us, 50000u);
    }

    float finish(bool pressure, bool waiting) {
        // World::bytes includes the resident terrain allocations. Even on
        // warmup or a missing clock, never request a burst under pressure.
        if (pressure) {
            halves_ = 2;
            credit_ = 0;
        } else if (count_) {
            if (!ready_ || invalid_) {
                credit_ = 0;
            } else if (stalled_ || sum_ * halves_ > 60000u * count_) {
                halves_ = std::max(2, halves_ / 2);
                credit_ = 0;
            } else if (busy_ || sum_ * (halves_ + 1) > 40000u * count_) {
                credit_ = 0;
            } else {
                credit_ += std::min(3, count());
                if (credit_ >= (waiting ? 3 : 6)) {
                    halves_ = std::min(8, halves_ + 1);
                    credit_ = 0;
                }
            }
        }
        ready_ |= count_ != 0;
        count_ = sum_ = 0;
        invalid_ = stalled_ = busy_ = false;
        return halves_ * 0.5f;
    }
};
} // namespace mc::live
