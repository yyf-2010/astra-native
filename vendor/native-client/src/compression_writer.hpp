#pragma once
#include "wire.hpp"
#include "zlib_arena.hpp"
namespace mc {
enum class CompressionWriteError { none, input_limit, wire_limit, zlib_memory, deflate_failed, sink_rejected };
// Encodes one complete ID+data body, then emits one complete framed packet.
// No send queue; span expires on return. Sink cannot reenter this writer.
class CompressionWriter {
public:
    static constexpr size_t body_cap=4096, wire_cap=4096, arena_cap=196608;
private:
    using Arena=ZlibArena<arena_cap>;
    Arena arena_;
    std::array<uint8_t,wire_cap+3> wire_{};
    int32_t threshold_=-1;
    CompressionWriteError error_=CompressionWriteError::none;
    bool fail(CompressionWriteError e) { if(error_==CompressionWriteError::none) error_=e; return false; }
public:
    void threshold(int32_t value) { threshold_=value; }
    CompressionWriteError error() const { return error_; }
    size_t zlib_peak() const { return arena_.peak; }
    template<class Sink> bool write(const uint8_t* body,size_t size,Sink sink) {
        if(error_!=CompressionWriteError::none) return false;
        if(size==0 || size>body_cap) return fail(CompressionWriteError::input_limit);
        size_t frame_size=0;
        // Keep 3 bytes reserved for the outer length until the final size is known.
        if(threshold_<0) {
            std::memcpy(wire_.data()+3,body,size); frame_size=size;
        } else if(size<static_cast<uint32_t>(threshold_)) {
            if(size+1>wire_cap) return fail(CompressionWriteError::wire_limit);
            wire_[3]=0; std::memcpy(wire_.data()+4,body,size); frame_size=size+1;
        } else {
            uint8_t length[5]; const auto prefix=encode(static_cast<int32_t>(size),length);
            std::memcpy(wire_.data()+3,length,prefix);
            arena_.used=0; arena_.exhausted=false;
            z_stream stream{}; stream.zalloc=&Arena::allocate; stream.zfree=&Arena::release; stream.opaque=&arena_;
            // Full zlib wrapper/window, smaller bounded deflate hash tables (memLevel=1).
            int result=deflateInit2(&stream,Z_DEFAULT_COMPRESSION,Z_DEFLATED,15,1,Z_DEFAULT_STRATEGY);
            if(result!=Z_OK) return fail(arena_.exhausted?CompressionWriteError::zlib_memory:CompressionWriteError::deflate_failed);
            stream.next_in=const_cast<Bytef*>(body); stream.avail_in=static_cast<uInt>(size);
            stream.next_out=wire_.data()+3+prefix; stream.avail_out=static_cast<uInt>(wire_cap-prefix);
            result=deflate(&stream,Z_FINISH);
            const auto produced=static_cast<size_t>(stream.total_out); const auto remaining=stream.avail_in;
            const bool full=stream.avail_out==0;
            deflateEnd(&stream);
            if(arena_.exhausted) return fail(CompressionWriteError::zlib_memory);
            if(result!=Z_STREAM_END || remaining) return fail(full?CompressionWriteError::wire_limit:CompressionWriteError::deflate_failed);
            frame_size=prefix+produced;
        }
        uint8_t length[5]; const auto prefix=encode(static_cast<int32_t>(frame_size),length);
        std::memmove(wire_.data()+prefix,wire_.data()+3,frame_size);
        std::memcpy(wire_.data(),length,prefix);
        return sink(wire_.data(),prefix+frame_size)?true:fail(CompressionWriteError::sink_rejected);
    }
};
}
