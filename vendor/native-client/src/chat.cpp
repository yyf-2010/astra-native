#include "chat.hpp"
#include "live_client.hpp"
#include <chrono>
#include <random>

namespace mc::live {
namespace {
bool valid(std::string_view text) {
    if (text.empty() || text.size()>1024 || text=="/" || text.starts_with("/ ")) return false;
    size_t units = 0;
    for (size_t i=0; i<text.size();) {
        const uint8_t lead = text[i++];
        if (lead < 32 || lead == 127 || (lead >= 128 && lead < 194) || lead >= 245) return false;
        unsigned bytes = lead<128 ? 0 : lead<224 ? 1 : lead<240 ? 2 : 3;
        if (i+bytes>text.size()) return false;
        if (bytes) {
            const uint8_t second=text[i];
            if ((lead==194 && second==167) || (lead==224 && second<160) ||
                (lead==237 && second>=160) || (lead==240 && second<144) ||
                (lead==244 && second>=144)) return false;
        }
        units += bytes==3 ? 2 : 1;
        while (bytes--) if ((uint8_t(text[i++]) & 0xc0)!=0x80) return false;
    }
    return units<=256;
}

bool decoration(In& r) {
    int32_t count, kind;
    std::string_view key;
    if (!r.string(key,1024) || !r.count(count,16)) return false;
    while (count--) if (!r.count(kind,2)) return false;
    return r.nbt();
}

bool sender(In& r, Text& name) {
    int32_t holder;
    bool target;
    if (!r.count(holder,65536)) return false;
    if (!holder && !(decoration(r) && decoration(r))) return false;
    return name.component(r) && r.flag(target) && (!target || r.nbt()) && !r.n;
}
} // namespace

void ChatSession::track(const uint8_t* signature, bool visible) {
    if (!signature || (has_last_ && !std::memcmp(signature,last_.data(),last_.size()))) return;
    std::memcpy(last_.data(),signature,last_.size());
    has_last_=true;
    ++pending_;
    // Only the low byte of the Java list checksum is part of this update.
    uint8_t value=1;
    for (uint8_t b : last_) value=uint8_t(31u*value+b);
    std::move(checks_.begin()+1,checks_.end(),checks_.begin());
    checks_.back()=value;
    acknowledged_=(acknowledged_>>1) | (visible ? 1u<<19 : 0u);
}

bool ChatSession::receive(In r, bool player, Events& events, PlayReply reply) {
    Text content, name;
    const uint8_t* signature=nullptr;
    bool visible=true;
    if (player) {
        int32_t v, previous;
        bool present;
        std::string_view plain;
        if (!r.var(v) || !r.skip(16) || !r.var(v) || !r.flag(present)) return false;
        if (present) {
            signature=r.p;
            if (!r.skip(256)) return false;
        }
        if (!r.string(plain,1024) || !r.skip(16) || !r.count(previous,20)) return false;
        while (previous--)
            if (!r.count(v,65536) || (!v && !r.skip(256))) return false;
        if (!r.flag(present)) return false;
        if (present) {
            if (!content.component(r)) return false;
        } else content.add(plain);
        if (!r.count(v,2)) return false;
        visible=v==0;
        if (v==2 && (!r.count(v,64) || !r.skip(size_t(v)*8))) return false;
    } else if (!content.component(r)) return false;
    if (!sender(r,name)) return false;
    if (visible && content.length) {
        std::string line;
        if (name.length) line=std::string("<")+name.value+"> ";
        line+=content.value;
        events.notice("CHAT",line.c_str());
    }
    track(signature,visible);
    if (pending_>64) {
        Out<8> ack(5);
        ack.var(int32_t(pending_));
        if (!ack.send(reply)) return false;
        pending_=0;
    }
    return true;
}

bool ChatSession::submit(const ChatRequest& input, Events& events, PlayReply reply) {
    const auto text=std::string_view(input.text);
    const auto id=std::to_string(input.id);
    if (!valid(text)) {
        events.notice("TALK_ERROR",id.c_str());
        return true;
    }
    const bool command=text.front()=='/';
    Out<1100> packet(command ? 6 : 8);
    packet.string(command ? text.substr(1) : text);
    if (!command) {
        auto long_value=[&](uint64_t value) {
            for (int n=56;n>=0;n-=8) packet.byte(uint8_t(value>>n));
        };
        using namespace std::chrono;
        long_value(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
        std::random_device random;
        long_value((uint64_t(random())<<32) | random());
        packet.byte(0); // unsigned offline chat
        packet.var(int32_t(pending_));
        for (int shift=0;shift<24;shift+=8) packet.byte(uint8_t(acknowledged_>>shift));
        uint8_t checksum=1;
        for (size_t i=0;i<checks_.size();++i)
            if (acknowledged_ & (1u<<i)) checksum=uint8_t(31u*checksum+checks_[i]);
        packet.byte(checksum ? checksum : 1);
    }
    if (!packet.send(reply)) return false;
    if (!command) pending_=0;
    events.notice("TALK_SENT",id.c_str());
    return true;
}
} // namespace mc::live
