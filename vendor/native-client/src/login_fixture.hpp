#pragma once
#include "wire.hpp"
#include "configuration_data.hpp"
#include "play_login.hpp"
#include "play_consumer.hpp"
#include <array>
#include <string_view>
#include <vector>

namespace mc {
// Memory-only offline fixture seam. No network or account authentication implementation.
enum class AuthMode { offline_fixture, unsupported, local_offline };
struct FixtureIdentity { std::array<uint8_t,16> uuid{}; std::string_view username; };
struct Authentication {
    virtual ~Authentication()=default;
    virtual AuthMode mode() const=0;
    virtual bool identity(FixtureIdentity& out) const=0;
};
enum class LoginState { fresh, login, configuration, simulated_play, failed };
enum class Direction { clientbound, serverbound };
enum class LoginError {
    none, wrong_state, wrong_direction, malformed, frame_limit, truncated,
    session_limit, authentication, identity_mismatch, output_rejected,
    unsupported_encryption, unsupported_compression, unsupported_resource_pack,
    unsupported_registry, unsupported_profile, unsupported_packet, disconnected, clock_regression, configuration_invalid, configuration_rejected, configuration_incomplete
};
// Optional injected monotonic clock, used only for measurements; no timer sends packets.
struct SessionClock {
    virtual ~SessionClock()=default;
    virtual uint64_t now_ms() const=0;
};
struct SessionMetrics {
    uint64_t keep_alive_received=0, keep_alive_replied=0;
    uint64_t started_ms=0, observed_ms=0, last_reply_ms=0, max_reply_gap_ms=0;
    size_t send_payload_capacity_peak=0;
    bool play_login_received=false, server_brand_received=false;
    uint32_t play_entity_id=0;
};
namespace fixture_detail {
using Bytes=std::vector<uint8_t>;
inline void integer(Bytes& out,int32_t value) {
    uint8_t bytes[5]; size_t n=encode(value,bytes); out.insert(out.end(),bytes,bytes+n);
}
inline void string(Bytes& out,std::string_view value) {
    integer(out,static_cast<int32_t>(value.size())); out.insert(out.end(),value.begin(),value.end());
}
inline Bytes frame(const Bytes& body) {
    Bytes out; out.reserve(body.size()+3); integer(out,static_cast<int32_t>(body.size())); out.insert(out.end(),body.begin(),body.end()); return out;
}
struct Reader {
    const uint8_t* data; size_t size, offset=0;
    bool integer(int32_t& value) {
        VarInt v;
        while(offset<size) {
            Result r=v.push(data[offset++]);
            if(r==Result::invalid) return false;
            if(r==Result::ready) { value=v.value(); return true; }
        }
        return false;
    }
    bool string(std::string_view& value,size_t cap) {
        int32_t n=0;
        if(!integer(n) || n<0 || static_cast<size_t>(n)>cap || static_cast<size_t>(n)>size-offset) return false;
        value=std::string_view(reinterpret_cast<const char*>(data+offset),static_cast<size_t>(n));
        offset+=static_cast<size_t>(n); return true;
    }
    bool done() const { return offset==size; }
};
}

// Protocol 774 minimal fixture only; not exposed through the TCP CLI.
// Emitter accepts an entire framed packet synchronously (true = accepted).
// Span/packet data is callback-scoped. Callbacks must not reenter this object.
class OfflineLoginFixture {
    Framer<4096> framer_;
    LoginState state_=LoginState::fresh;
    LoginError error_=LoginError::none;
    std::array<uint8_t,16> uuid_{};
    std::array<char,16> name_{};
    size_t name_size_=0, packets_=0;
    const SessionClock* clock_=nullptr;
    SessionMetrics metrics_{};
    bool time_started_=false;
    bool known_seen_=false, flags_seen_=false, local_offline_=false;
    ConfigurationDataConsumer* configuration_=nullptr;
    PlayConsumer* play_=nullptr;
    ConfigurationError configuration_error_=ConfigurationError::none;
    bool fail(LoginError e) { if(error_==LoginError::none) error_=e; state_=LoginState::failed; return false; }
    bool sample_time() {
        if(!clock_) return true;
        const auto now=clock_->now_ms();
        if(time_started_ && now<metrics_.observed_ms) return fail(LoginError::clock_regression);
        if(!time_started_) { metrics_.started_ms=now; time_started_=true; }
        metrics_.observed_ms=now; return true;
    }
    template<class Emit> bool send(const fixture_detail::Bytes& body,Emit& emit) {
        auto wire=fixture_detail::frame(body);
        const auto capacity=body.capacity()+wire.capacity();
        if(capacity>metrics_.send_payload_capacity_peak) metrics_.send_payload_capacity_peak=capacity;
        if(!emit(wire)) return fail(LoginError::output_rejected);
        return true;
    }
    template<class Emit> bool packet(const uint8_t* data,size_t size,Emit& emit) {
        using namespace fixture_detail;
        Reader r{data,size}; int32_t id=0;
        if(!r.integer(id) || id<0) return fail(LoginError::malformed);
        const bool config_keep_alive=state_==LoginState::configuration && id==4;
        const bool play_keep_alive=state_==LoginState::simulated_play && id==0x2b;
        if(config_keep_alive || play_keep_alive) {
            if(size-r.offset!=8) return fail(LoginError::malformed);
            ++metrics_.keep_alive_received;
            Bytes reply(9); reply[0]=config_keep_alive?4:0x1b;
            std::memcpy(reply.data()+1,data+r.offset,8); // Opaque network-order i64, exact echo.
            if(!send(reply,emit)) return false;
            if(metrics_.keep_alive_replied && clock_) {
                auto gap=metrics_.observed_ms-metrics_.last_reply_ms;
                if(gap>metrics_.max_reply_gap_ms) metrics_.max_reply_gap_ms=gap;
            }
            ++metrics_.keep_alive_replied; metrics_.last_reply_ms=metrics_.observed_ms;
            return true;
        }
        if(state_==LoginState::simulated_play && local_offline_ && id==0x30) {
            PlayLoginSummary summary;
            if(metrics_.play_login_received) return fail(LoginError::wrong_state);
            if(!validate_play_login(data,size,summary)) return fail(LoginError::malformed);
            metrics_.play_login_received=true; metrics_.play_entity_id=summary.entity_id;
            return true;
        }
        if(state_==LoginState::simulated_play && local_offline_ && play_) {
            struct Context {OfflineLoginFixture* self;Emit* emit;} context{this,&emit};
            PlayReply reply{&context,[](void* opaque,const uint8_t* p,size_t n){auto& c=*static_cast<Context*>(opaque);if(!n||n>4096)return false;return c.self->send(Bytes(p,p+n),*c.emit);}};
            const auto handled=play_->accept(data,size,reply);
            if(error_!=LoginError::none)return false;
            if(handled==PlayHandling::accepted)return true;
            return fail(handled==PlayHandling::unsupported?LoginError::unsupported_packet:LoginError::malformed);
        }
        if(state_==LoginState::simulated_play) return fail(LoginError::unsupported_packet);
        if(++packets_>32) return fail(LoginError::session_limit); // Setup packets only; no KA backlog.
        if(state_==LoginState::login) {
            switch(id) {
            case 0: return fail(LoginError::disconnected);
            case 1: return fail(LoginError::unsupported_encryption);
            case 3: return fail(LoginError::unsupported_compression);
            case 2: break;
            default: return fail(LoginError::unsupported_packet);
            }
            if(size-r.offset<16) return fail(LoginError::malformed);
            bool same=true;
            for(size_t i=0;i<16;++i) if(data[r.offset+i]!=uuid_[i]) same=false;
            r.offset+=16;
            std::string_view username; int32_t properties=0;
            if(!r.string(username,16) || !r.integer(properties) || properties<0) return fail(LoginError::malformed);
            if(properties!=0) return fail(LoginError::unsupported_profile);
            if(!r.done()) return fail(LoginError::malformed);
            if(!same || username!=std::string_view(name_.data(),name_size_)) return fail(LoginError::identity_mismatch);
            // Login Acknowledged is LOGIN serverbound 0x03, not Config 0x03.
            if(!send({3},emit)) return false;
            state_=LoginState::configuration;
            // Config Client Information: en_us, view 2, chat disabled, colors false,
            // no skin parts, right hand, filtering false, listings false, minimal particles.
            Bytes settings{0}; string(settings,"en_us");
            settings.insert(settings.end(),{2,2,0,0,1,0,0,2});
            return send(settings,emit);
        }
        if(state_!=LoginState::configuration) return fail(LoginError::wrong_state);
        switch(id) {
        case 1: {
            if(!local_offline_) return fail(LoginError::unsupported_packet);
            std::string_view channel,brand;
            if(!r.string(channel,128) || channel!="minecraft:brand") return fail(LoginError::unsupported_packet);
            if(!r.string(brand,128) || brand.empty() || !r.done()) return fail(LoginError::malformed);
            metrics_.server_brand_received=true;return true;
        }
        case 2: return fail(LoginError::disconnected);
        case 7: case 13: {
            if(!configuration_) return fail(LoginError::unsupported_registry);
            ConfigurationSummary summary;
            const auto kind=id==7?ConfigurationKind::registry:ConfigurationKind::tags;
            configuration_error_=validate_configuration_data(kind,data,size,summary,configuration_->limits());
            if(configuration_error_!=ConfigurationError::none) return fail(LoginError::configuration_invalid);
            if(!configuration_->accept(kind,data,size,summary)) return fail(LoginError::configuration_rejected);
            return true;
        }
        case 8: case 9: return fail(LoginError::unsupported_resource_pack);
        case 3:
            if(configuration_ && !configuration_->ready()) return fail(LoginError::configuration_incomplete);
            if(!r.done()) return fail(LoginError::malformed);
            if(!send({3},emit)) return false; // Config serverbound Finish Configuration.
            state_=LoginState::simulated_play; return true;
        case 14: { // Config clientbound Select Known Packs; select NONE, no registry cache.
            if(known_seen_) return fail(LoginError::wrong_state);
            int32_t count=0; if(!r.integer(count) || count<0 || count>16) return fail(LoginError::malformed);
            std::string_view field;
            for(int32_t i=0;i<count;++i) for(int j=0;j<3;++j) if(!r.string(field,128)) return fail(LoginError::malformed);
            if(!r.done()) return fail(LoginError::malformed);
            known_seen_=true; return send({7,0},emit);
        }
        case 12: {
            if(flags_seen_) return fail(LoginError::wrong_state);
            int32_t count=0; if(!r.integer(count) || count<0 || count>16) return fail(LoginError::malformed);
            std::string_view flag;
            for(int32_t i=0;i<count;++i) if(!r.string(flag,128)) return fail(LoginError::malformed);
            if(!r.done()) return fail(LoginError::malformed);
            flags_seen_=true; return true;
        }
        default: return fail(LoginError::unsupported_packet);
        }
    }
public:
    explicit OfflineLoginFixture(const SessionClock* clock=nullptr,ConfigurationDataConsumer* configuration=nullptr,PlayConsumer* play=nullptr)
        :clock_(clock),configuration_(configuration),play_(play) {}
    ConfigurationError configuration_error() const { return configuration_error_; }
    const SessionMetrics& metrics() const { return metrics_; }
    uint64_t bytes_received() const { return framer_.bytes; }
    // Measurement-only idle observation: deliberately has no emitter or send path.
    bool tick() {
        if(state_==LoginState::failed) return false;
        if(state_==LoginState::fresh) return fail(LoginError::wrong_state);
        return sample_time();
    }
    LoginState state() const { return state_; }
    LoginError error() const { return error_; }
    size_t peak() const { return framer_.peak; }
    template<class Emit> bool begin(const Authentication& auth,uint16_t port,Emit emit,std::string_view host="localhost") {
        using namespace fixture_detail;
        if(state_!=LoginState::fresh) return fail(LoginError::wrong_state);
        FixtureIdentity identity;
        if((auth.mode()!=AuthMode::offline_fixture && auth.mode()!=AuthMode::local_offline) || !auth.identity(identity) ||
           identity.username.empty() || identity.username.size()>16) return fail(LoginError::authentication);
        for(char c:identity.username) if(!((c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9') || c=='_')) return fail(LoginError::authentication);
        if(host.empty() || host.size()>255 || !port) return fail(LoginError::malformed);
        if(!sample_time()) return false;
        local_offline_=auth.mode()==AuthMode::local_offline;
        uuid_=identity.uuid; name_size_=identity.username.size();
        for(size_t i=0;i<name_size_;++i) name_[i]=identity.username[i];
        Bytes handshake{0}; integer(handshake,774); string(handshake,host);
        handshake.push_back(uint8_t(port>>8)); handshake.push_back(uint8_t(port)); integer(handshake,2);
        Bytes login{0}; string(login,identity.username); login.insert(login.end(),uuid_.begin(),uuid_.end());
        if(!send(handshake,emit) || !send(login,emit)) return false;
        state_=LoginState::login; return true;
    }
    template<class Emit> bool feed(Direction direction,const uint8_t* data,size_t size,Emit emit) {
        if(state_==LoginState::failed) return false;
        if(direction!=Direction::clientbound) return fail(LoginError::wrong_direction);
        if(state_!=LoginState::login && state_!=LoginState::configuration && state_!=LoginState::simulated_play) return fail(LoginError::wrong_state);
        if(!sample_time()) return false;
        // Bound each feed, not lifetime bytes: ongoing KA sessions need no input history.
        if(size>131072) return fail(LoginError::session_limit);
        bool ok=framer_.feed(data,size,[&](const uint8_t* p,size_t n){return packet(p,n,emit);});
        if(!ok && error_==LoginError::none) return fail(LoginError::frame_limit);
        return ok;
    }
    // Complete decoded packet entry for an external bounded framing layer.
    // Do not mix with a partially buffered feed(); body excludes Length/Data Length.
    template<class Emit> bool feed_packet(Direction direction,const uint8_t* data,size_t size,Emit emit) {
        if(state_==LoginState::failed) return false;
        if(direction!=Direction::clientbound) return fail(LoginError::wrong_direction);
        if(state_!=LoginState::login && state_!=LoginState::configuration && state_!=LoginState::simulated_play) return fail(LoginError::wrong_state);
        if(!framer_.finish() || size==0) return fail(LoginError::frame_limit);
        if(size>4096) {
            // Large allowance is ONLY for Configuration Registry/Tags and an explicit consumer.
            fixture_detail::Reader header{data,size}; int32_t id=0;
            if(!header.integer(id))return fail(LoginError::frame_limit);
            const bool config=state_==LoginState::configuration && configuration_ && (id==7||id==13) && valid_configuration_limits(configuration_->limits()) && size<=configuration_->limits().packet;
            const bool play=state_==LoginState::simulated_play && local_offline_ && play_ && play_->allows_large(id,size);
            if(!config && !play)return fail(LoginError::frame_limit);
        }
        if(!sample_time()) return false;
        return packet(data,size,emit);
    }
    bool finish() {
        if(state_==LoginState::failed) return false;
        if(!framer_.finish() || state_!=LoginState::simulated_play) return fail(LoginError::truncated);
        return true;
    }
};
}
