#pragma once

#include "live_wire.hpp"

namespace mc::live {

// Protocol 774 sign model. The caller serializes access and clears it on
// dimension or session changes. Packet bodies exclude the VarInt packet ID.
class SignEditor {
public:
    bool observe(In r); // 0x06, replaces the cached sign on success
    bool open(In r);    // 0x3a, starts a new draft on success
    bool active() const { return active_; }
    const char* line(unsigned index) const; // Empty when inactive or out of range.
    bool update(unsigned index, std::string_view s); // Rejects invalid edits.
    bool submit(PlayReply reply); // 0x3b, closes the draft on successful send.
    void clear();

private:
    static constexpr unsigned line_count = 4;
    static constexpr size_t max_bytes = 180;
    using Lines = char[line_count][max_bytes + 1];

    Lines observed_[2]{};
    Lines draft_{};
    uint8_t observed_pos_[8]{};
    uint8_t draft_pos_[8]{};
    bool known_ = false;
    bool active_ = false;
    bool front_ = false;
};

} // namespace mc::live
