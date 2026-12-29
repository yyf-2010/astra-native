#pragma once
#include <cstddef>
#include <cstdint>
namespace mc {
enum class PlayHandling { accepted, unsupported, malformed };
struct PlayReply { void* context; bool (*send)(void*,const uint8_t*,size_t); };
struct PlayConsumer {
    virtual ~PlayConsumer()=default;
    virtual PlayHandling accept(const uint8_t*,size_t,PlayReply)=0;
    virtual bool allows_large(int32_t,size_t) const{return false;}
};
}
