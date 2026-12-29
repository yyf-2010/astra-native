#pragma once
#include "tcp_transport.hpp"
#include "compressed_session.hpp"
#include <algorithm>
#include <limits>
namespace mc {
struct TcpTimeouts { uint32_t connect_ms,read_ms,write_ms,total_ms; };
enum class TcpRunCode { clean_eof, half_frame_eof, premature_eof, invalid_input, io_error, timeout, budget_exhausted, protocol_error, clock_error };
enum class TcpOperation { none, connect, read, write };
struct TcpRunResult {
    TcpRunCode code=TcpRunCode::invalid_input;
    TcpOperation operation=TcpOperation::none;
    IoCode io=IoCode::progress; int native_error=0, close_error=0;
    uint64_t received=0, sent=0;
    bool eof_at_boundary=false;
    CompressedSessionError protocol=CompressedSessionError::none;
    CompressionError framing=CompressionError::none;
    LoginError login=LoginError::none;
};
// Single attempt, closes on every return. Never constructs/chooses an address or auth mode.
// In this phase auth is explicitly offline_fixture and success is simulated Play only.
inline TcpRunResult run_tcp_session(TcpClientTransport& tcp,CompressedOfflineSession& session,
                                   const Authentication& auth,const TcpEndpoint& endpoint,const TcpTimeouts& limits) {
    TcpRunResult result;
    auto execute=[&]() {
        if(!valid_numeric_endpoint(endpoint) || !limits.connect_ms || limits.connect_ms>60000 ||
           !limits.read_ms || limits.read_ms>60000 || !limits.write_ms || limits.write_ms>60000 ||
           !limits.total_ms || limits.total_ms>3600000) return;
        uint64_t start=0;
        if(!tcp.time(start) || start>std::numeric_limits<uint64_t>::max()-limits.total_ms) { result.code=TcpRunCode::clock_error; return; }
        const auto budget=start+limits.total_ms;
        auto deadline=[&](uint32_t duration,uint64_t& out) {
            uint64_t now=0; if(!tcp.time(now)) { result.code=TcpRunCode::clock_error; return false; }
            if(now>=budget) { result.code=TcpRunCode::budget_exhausted; return false; }
            out=now+std::min<uint64_t>(duration,budget-now); return true;
        };
        auto io_failure=[&](IoResult io,TcpOperation operation) {
            result.io=io.code; result.native_error=io.native_error; result.operation=operation;
            uint64_t now=0;
            if(io.code==IoCode::clock_error || !tcp.time(now)) result.code=TcpRunCode::clock_error;
            else if(io.code==IoCode::timeout) result.code=now>=budget?TcpRunCode::budget_exhausted:TcpRunCode::timeout;
            else result.code=TcpRunCode::io_error;
        };
        uint64_t end=0; if(!deadline(limits.connect_ms,end)) return;
        auto connected=tcp.connect(endpoint,end);
        if(connected.code!=IoCode::progress) { io_failure(connected,TcpOperation::connect); return; }
        bool write_failed=false;
        auto emit=[&](const uint8_t* data,size_t size) {
            uint64_t until=0;
            if(!deadline(limits.write_ms,until)) { write_failed=true; result.operation=TcpOperation::write; return false; }
            auto io=tcp.write_all(data,size,until);
            if(io.code!=IoCode::progress) { io_failure(io,TcpOperation::write); write_failed=true; return false; }
            return true;
        };
        auto protocol_failure=[&]() { if(!write_failed) result.code=TcpRunCode::protocol_error; };
        if(!session.begin(auth,endpoint.port,emit,endpoint.address)) { protocol_failure(); return; }
        std::array<uint8_t,512> buffer{};
        for(;;) {
            if(!deadline(limits.read_ms,end)) { result.operation=TcpOperation::read; return; }
            auto io=tcp.read_some(buffer.data(),buffer.size(),end);
            if(io.code==IoCode::eof) {
                result.eof_at_boundary=session.at_packet_boundary();
                if(!result.eof_at_boundary) { session.finish(); result.code=TcpRunCode::half_frame_eof; }
                else if(session.state()!=LoginState::simulated_play) { session.finish(); result.code=TcpRunCode::premature_eof; }
                else result.code=session.finish()?TcpRunCode::clean_eof:TcpRunCode::protocol_error;
                return;
            }
            if(io.code!=IoCode::progress) { io_failure(io,TcpOperation::read); return; }
            if(!session.feed(Direction::clientbound,buffer.data(),io.count,emit)) { protocol_failure(); return; }
        }
    };
    // Production emitters/clock/backend are required not to throw; even an exception closes.
    struct Guard { TcpClientTransport& tcp; ~Guard(){tcp.close();} } guard{tcp};
    execute(); tcp.close();
    if(result.code!=TcpRunCode::clean_eof) session.cancel();
    result.close_error=tcp.close_error(); result.received=tcp.received(); result.sent=tcp.sent();
    result.protocol=session.error(); result.framing=session.receive_error(); result.login=session.session_error();
    return result;
}
}
