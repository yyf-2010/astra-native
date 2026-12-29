#pragma once
#include "wire.hpp"
#include "receive_budget.hpp"
#include "zlib_arena.hpp"
#include <algorithm>
#include <limits>

namespace mc {
enum class CompressionPhase { login, other };
enum class CompressionDirection { clientbound, serverbound };
enum class CompressionError {
    none, framing, header, threshold, declared_limit, output_limit,
    inflate_failed, length_mismatch, trailing_input, zlib_memory,
    truncated, sink_rejected, context, reentrant, receive_budget, invalid_limits
};

// Receive-only, synchronous framing/decompression. Does not authenticate or run Login.
// Sink spans expire on return. Never reenter feed(); only accept_login_set_compression()
// may be called from a packet callback, once for that complete Login CB packet.
class CompressionFramer {
public:
    static constexpr size_t wire_cap=4096, output_cap=4096, arena_cap=65536;
private:
    using Arena=ZlibArena<arena_cap>;
    Arena arena_;
    BudgetedFramer framer_;
    ReceiveBudget* budget_;
    ReceiveLimits limits_;
    std::array<uint8_t,output_cap> output_{};
    int32_t threshold_=-1;
    CompressionError error_=CompressionError::none;
    bool feeding_=false, callback_=false, switched_=false;
    size_t output_peak_=0;
    bool fail(CompressionError error) { if(error_==CompressionError::none) error_=error; return false; }
    static bool integer(const uint8_t* data,size_t size,size_t& offset,int32_t& value) {
        VarInt v;
        while(offset<size) {
            auto result=v.push(data[offset++]);
            if(result==Result::invalid) return false;
            if(result==Result::ready) { value=v.value(); return true; }
        }
        return false;
    }
    template<class Sink> bool deliver(const uint8_t* data,size_t size,Sink& sink) {
        callback_=true; switched_=false;
        bool ok=sink(data,size);
        callback_=false;
        if(error_!=CompressionError::none) return false;
        return ok?true:fail(CompressionError::sink_rejected);
    }
    template<class Sink> bool decode(const uint8_t* data,size_t size,Sink& sink) {
        if(threshold_<0) {
            if(size>limits_.decoded) return fail(CompressionError::declared_limit);
            return deliver(data,size,sink);
        }
        size_t offset=0; int32_t declared=0;
        if(!integer(data,size,offset,declared) || declared<0 || offset==size) return fail(CompressionError::header);
        if(declared==0) {
            if(size-offset>limits_.decoded) return fail(CompressionError::declared_limit);
            // Deliberately strict canonical-sender policy, not vanilla-client tolerance.
            if(size-offset>=static_cast<uint32_t>(threshold_)) return fail(CompressionError::threshold);
            return deliver(data+offset,size-offset,sink);
        }
        if(static_cast<uint32_t>(declared)>limits_.decoded) return fail(CompressionError::declared_limit);
        if(declared<threshold_) return fail(CompressionError::threshold);
        ReceiveBlock decoded;
        auto* output=output_.data(); size_t output_size=output_.size();
        if(static_cast<size_t>(declared)>output_.size()) {
            if(!decoded.acquire(budget_,static_cast<size_t>(declared))) return fail(CompressionError::receive_budget);
            output=decoded.data(); output_size=static_cast<size_t>(declared);
        }
        arena_.used=0; arena_.exhausted=false;
        z_stream stream{};
        stream.zalloc=&Arena::allocate; stream.zfree=&Arena::release; stream.opaque=&arena_;
        int status=inflateInit(&stream);
        if(status!=Z_OK) return fail(arena_.exhausted?CompressionError::zlib_memory:CompressionError::inflate_failed);
        // Full bounded input and output available: one Z_FINISH call must end the stream.
        stream.next_in=const_cast<Bytef*>(data+offset);
        stream.avail_in=static_cast<uInt>(size-offset);
        stream.next_out=output; stream.avail_out=static_cast<uInt>(output_size);
        status=inflate(&stream,Z_FINISH);
        const auto produced=static_cast<size_t>(stream.total_out);
        const auto remaining=stream.avail_in;
        const bool full=stream.avail_out==0;
        output_peak_=std::max(output_peak_,produced);
        inflateEnd(&stream);
        if(arena_.exhausted) return fail(CompressionError::zlib_memory);
        if(status!=Z_STREAM_END) return fail(full?CompressionError::output_limit:CompressionError::inflate_failed);
        if(remaining!=0) return fail(CompressionError::trailing_input);
        if(produced!=static_cast<size_t>(declared)) return fail(CompressionError::length_mismatch);
        return deliver(output,produced,sink);
    }
public:
    explicit CompressionFramer(ReceiveBudget* budget=nullptr,ReceiveLimits limits={})
        :framer_(budget,limits.wire),budget_(budget),limits_(limits) {
        if(!limits.wire || !limits.decoded || limits.wire>524288 || limits.decoded>2097152 ||
           ((limits.wire>4096 || limits.decoded>4096) && !budget)) error_=CompressionError::invalid_limits;
    }
    void cancel() { if(!feeding_) framer_.abort(); }
    bool at_packet_boundary() const { return error_==CompressionError::none && framer_.finish(); }
    int32_t threshold() const { return threshold_; }
    CompressionError error() const { return error_; }
    size_t wire_peak() const { return framer_.peak; }
    size_t output_peak() const { return output_peak_; }
    size_t zlib_peak() const { return arena_.peak; }
    uint64_t consumed() const { return framer_.bytes; }
    // Caller owns phase/direction routing. The packet must be current complete ID+data.
    // Commits mode before feed() processes the next frame, including in the same buffer.
    bool accept_login_set_compression(CompressionPhase phase,CompressionDirection direction,
                                     const uint8_t* data,size_t size) {
        if(error_!=CompressionError::none) return false;
        if(!callback_ || switched_ || phase!=CompressionPhase::login || direction!=CompressionDirection::clientbound)
            return fail(CompressionError::context);
        size_t offset=0; int32_t id=0,value=0;
        if(!integer(data,size,offset,id) || id!=3 || !integer(data,size,offset,value) || offset!=size)
            return fail(CompressionError::header);
        threshold_=value; switched_=true; return true;
    }
    template<class Sink> bool feed(const uint8_t* data,size_t size,Sink sink) {
        if(error_!=CompressionError::none) return false;
        if(feeding_) return fail(CompressionError::reentrant);
        feeding_=true;
        bool ok=framer_.feed(data,size,[&](const uint8_t* p,size_t n){return decode(p,n,sink);});
        feeding_=false;
        if(!ok && error_==CompressionError::none) fail(framer_.budget_failed()?CompressionError::receive_budget:CompressionError::framing);
        if(!ok || error_!=CompressionError::none) framer_.abort();
        return ok && error_==CompressionError::none;
    }
    bool finish() {
        if(error_!=CompressionError::none) {framer_.abort();return false;}
        if(!framer_.finish()) {framer_.abort();return fail(CompressionError::truncated);}
        return true;
    }
};
}
