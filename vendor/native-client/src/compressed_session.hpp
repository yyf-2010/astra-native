#pragma once
#include "compression.hpp"
#include "compression_writer.hpp"
#include "login_fixture.hpp"
namespace mc {
enum class CompressedSessionError { none, state, direction, input_limit, receive, transmit, session, reentrant, cancelled };
// Optional compressed transport adapter around the SAME C2 offline state machine.
// Still memory-only, offline_fixture authentication, no TCP/encryption/registry/world.
// External emitter receives a callback-scoped complete wire span, true=accepted.
struct SessionPacketTrace {
    virtual ~SessionPacketTrace()=default;
    virtual void packet(bool outbound,LoginState phase,const uint8_t*,size_t,bool accepted) noexcept=0;
};
class CompressedOfflineSession {
    CompressionFramer reader_;
    CompressionWriter writer_;
    OfflineLoginFixture session_;
    CompressedSessionError error_=CompressedSessionError::none;
    bool busy_=false;
    SessionPacketTrace* trace_=nullptr;
    bool fail(CompressedSessionError e) {
        if(error_==CompressedSessionError::none) error_=e;
        if(!busy_) reader_.cancel();
        return false;
    }
    template<class Emit> bool outbound(const fixture_detail::Bytes& legacy,Emit& emit) {
        fixture_detail::Reader r{legacy.data(),legacy.size()}; int32_t length=0;
        if(!r.integer(length) || length<1 || static_cast<size_t>(length)!=legacy.size()-r.offset) return fail(CompressedSessionError::transmit);
        bool ok=writer_.write(legacy.data()+r.offset,static_cast<size_t>(length),[&](const uint8_t* p,size_t n){
            return emit(p,n) && error_==CompressedSessionError::none;
        });
        if(trace_) trace_->packet(true,session_.state(),legacy.data()+r.offset,static_cast<size_t>(length),ok);
        if(!ok) return fail(CompressedSessionError::transmit);
        return true;
    }
public:
    explicit CompressedOfflineSession(const SessionClock* clock=nullptr,ConfigurationDataConsumer* configuration=nullptr,
                                      ReceiveBudget* budget=nullptr,ReceiveLimits limits={},SessionPacketTrace* trace=nullptr,PlayConsumer* play=nullptr)
        :reader_(budget,limits),session_(clock,configuration,play),trace_(trace) {}
    void cancel() { if(!busy_) fail(CompressedSessionError::cancelled); }
    bool at_packet_boundary() const { return error_==CompressedSessionError::none && reader_.at_packet_boundary(); }
    LoginState state() const { return error_==CompressedSessionError::none?session_.state():LoginState::failed; }
    CompressedSessionError error() const { return error_; }
    LoginError session_error() const { return session_.error(); }
    CompressionError receive_error() const { return reader_.error(); }
    CompressionWriteError transmit_error() const { return writer_.error(); }
    int32_t threshold() const { return reader_.threshold(); }
    const SessionMetrics& metrics() const { return session_.metrics(); }
    size_t receive_zlib_peak() const { return reader_.zlib_peak(); }
    size_t transmit_zlib_peak() const { return writer_.zlib_peak(); }
    uint64_t consumed() const { return reader_.consumed(); }
    template<class Emit> bool begin(const Authentication& auth,uint16_t port,Emit emit,std::string_view host="localhost") {
        if(error_!=CompressedSessionError::none) return false;
        if(busy_) return fail(CompressedSessionError::reentrant);
        busy_=true;
        bool ok=session_.begin(auth,port,[&](const fixture_detail::Bytes& wire){return outbound(wire,emit);},host);
        busy_=false;
        if(!ok) return fail(CompressedSessionError::session);
        return error_==CompressedSessionError::none;
    }
    template<class Emit> bool feed(Direction direction,const uint8_t* data,size_t size,Emit emit) {
        if(error_!=CompressedSessionError::none) return false;
        if(busy_) return fail(CompressedSessionError::reentrant);
        if(direction!=Direction::clientbound) return fail(CompressedSessionError::direction);
        if(session_.state()==LoginState::fresh || session_.state()==LoginState::failed) return fail(CompressedSessionError::state);
        if(size>131072) return fail(CompressedSessionError::input_limit);
        busy_=true;
        bool ok=reader_.feed(data,size,[&](const uint8_t* p,size_t n){
            fixture_detail::Reader r{p,n}; int32_t id=0;
            if(session_.state()==LoginState::login && r.integer(id) && id==3) {
                // Receive old format first; commit BOTH directions before next packet.
                if(!reader_.accept_login_set_compression(CompressionPhase::login,CompressionDirection::clientbound,p,n)) return false;
                writer_.threshold(reader_.threshold()); return true;
            }
            const auto phase=session_.state();
            bool accepted=session_.feed_packet(direction,p,n,[&](const fixture_detail::Bytes& wire){return outbound(wire,emit);});
            if(trace_) trace_->packet(false,phase,p,n,accepted);
            if(!accepted) return fail(CompressedSessionError::session);
            return true;
        });
        busy_=false;
        if(!ok) return fail(CompressedSessionError::receive);
        return error_==CompressedSessionError::none;
    }
    bool tick() {
        if(error_!=CompressedSessionError::none) return false;
        if(busy_) return fail(CompressedSessionError::reentrant);
        return session_.tick()?true:fail(CompressedSessionError::session);
    }
    bool finish() {
        if(error_!=CompressedSessionError::none) return false;
        if(busy_) return fail(CompressedSessionError::reentrant);
        if(!reader_.finish()) return fail(CompressedSessionError::receive);
        return session_.finish()?true:fail(CompressedSessionError::session);
    }
};
}
