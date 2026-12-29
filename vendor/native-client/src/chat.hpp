#pragma once
#include "live_wire.hpp"
#include <string>

namespace mc::live {
struct Events;

struct ChatRequest {
    uint64_t id = 0;
    std::string text;
};

// Protocol 774, offline account. A slash command has its own packet, while
// ordinary chat includes a timestamp and an acknowledgement window.
class ChatSession {
  public:
    bool receive(In, bool player, Events&, PlayReply);
    bool submit(const ChatRequest&, Events&, PlayReply);

  private:
    unsigned pending_ = 0;
    uint32_t acknowledged_ = 0;
    std::array<uint8_t,20> checks_{};
    std::array<uint8_t,256> last_{};
    bool has_last_ = false;
    void track(const uint8_t*, bool visible);
};
} // namespace mc::live
