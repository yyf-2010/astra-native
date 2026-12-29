#pragma once
#include "wire.hpp"
#include <string_view>
namespace mc {
struct PlayLoginSummary { uint32_t entity_id=0; size_t worlds=0; int32_t dimension=0,view_distance=0; bool secure_chat=false; uint8_t mode=0; };
// Protocol 774 CB Play Login (0x30) + SpawnInfo. Structural confirmation, not world loading.
inline bool validate_play_login(const uint8_t* p,size_t n,PlayLoginSummary& out) {
    if(n>4096)return false;
    size_t pos=0;
    auto skip=[&](size_t count){if(count>n-pos)return false;pos+=count;return true;};
    auto integer=[&](int32_t& v){VarInt d;while(pos<n){auto r=d.push(p[pos++]);if(r==Result::invalid)return false;if(r==Result::ready){v=d.value();return true;}}return false;};
    auto boolean=[&](bool& v){if(pos==n || p[pos]>1)return false;v=p[pos++]!=0;return true;};
    auto string=[&](){int32_t size=0;return integer(size) && size>0 && size<=256 && skip(static_cast<size_t>(size));};
    int32_t id=0,count=0,value=0;bool flag=false;
    if(!integer(id) || id!=0x30 || n-pos<4)return false;
    PlayLoginSummary result;
    result.entity_id=(uint32_t(p[pos])<<24)|(uint32_t(p[pos+1])<<16)|(uint32_t(p[pos+2])<<8)|p[pos+3];pos+=4;
    if(!boolean(flag) || !integer(count) || count<1 || count>16)return false;
    result.worlds=static_cast<size_t>(count);for(int32_t i=0;i<count;++i)if(!string())return false;
    if(!integer(value) || value<0 || !integer(result.view_distance) || result.view_distance<0 || result.view_distance>128 || !integer(value) || value<0 || value>128)return false;
    for(int i=0;i<3;++i)if(!boolean(flag))return false;
    if(!integer(result.dimension) || result.dimension<0 || !string() || !skip(8) || n-pos<2)return false;
    if(p[pos]>3 || (p[pos+1]>3 && p[pos+1]!=255))return false;
    result.mode=p[pos];
    pos+=2;
    if(!boolean(flag) || !boolean(flag) || !boolean(flag))return false;
    if(flag && (!string() || !skip(8)))return false; // optional GlobalPos (dimension string + packed position)
    if(!integer(value) || value<0 || !integer(value) || !boolean(result.secure_chat) || pos!=n)return false;
    out=result;return true;
}
}
