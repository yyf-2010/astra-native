#pragma once
#include "wire.hpp"
#include <string_view>
namespace mc {
enum class ConfigurationKind { registry, tags };
enum class ConfigurationError { none, truncated, malformed, limit, wrong_packet, unsupported_root, trailing };
struct ConfigurationLimits { size_t packet=4096, nodes=1024, depth=16, tags=256, tag_ids=2048; };
inline bool valid_configuration_limits(ConfigurationLimits limits) {
    return limits.packet>0 && limits.packet<=32768 && limits.nodes>0 && limits.nodes<=2048 && limits.depth>0 && limits.depth<=20 && limits.tags>0 && limits.tags<=1024 && limits.tag_ids>0 && limits.tag_ids<=8192;
}
struct ConfigurationSummary {
    size_t entries=0, nbt_present=0, nbt_absent=0, nbt_nodes=0, nbt_depth=0;
    size_t tag_registries=0, tags=0, tag_ids=0;
};
namespace config_detail {
// Structural scanner only: no tree allocation, string decoding, registry ID resolution,
// default-data synthesis or semantic interpretation. Java network NBT, big endian.
struct Scanner {
    const uint8_t* data; size_t size, offset=0;
    ConfigurationSummary& summary;
    ConfigurationError error=ConfigurationError::none;
    ConfigurationLimits limits{};
    bool fail(ConfigurationError e) { if(error==ConfigurationError::none) error=e; return false; }
    bool take(size_t n) { if(n>size-offset) return fail(ConfigurationError::truncated); offset+=n; return true; }
    bool byte(uint8_t& v) { if(offset==size) return fail(ConfigurationError::truncated); v=data[offset++]; return true; }
    bool varint(int32_t& value) {
        VarInt v;
        while(offset<size) {
            const auto r=v.push(data[offset++]);
            if(r==Result::invalid) return fail(ConfigurationError::malformed);
            if(r==Result::ready) { value=v.value(); return true; }
        }
        return fail(ConfigurationError::truncated);
    }
    bool count(size_t& n,size_t cap) {
        int32_t value=0; if(!varint(value)) return false;
        if(value<0) return fail(ConfigurationError::malformed);
        n=static_cast<size_t>(value); return n<=cap?true:fail(ConfigurationError::limit);
    }
    bool protocol_string() {
        size_t n=0; if(!count(n,256)) return false;
        if(n==0) return fail(ConfigurationError::malformed);
        return take(n); // Byte-length check only; resource identifier semantics deferred.
    }
    bool nbt_string() {
        uint8_t hi=0,lo=0; if(!byte(hi) || !byte(lo)) return false;
        const size_t n=(size_t(hi)<<8)|lo;
        if(n>1024) return fail(ConfigurationError::limit);
        return take(n); // MUTF-8 bytes kept opaque; no Unicode semantic validation.
    }
    bool nbt_count(size_t& n) {
        if(size-offset<4) return fail(ConfigurationError::truncated);
        const uint32_t v=(uint32_t(data[offset])<<24)|(uint32_t(data[offset+1])<<16)|
                         (uint32_t(data[offset+2])<<8)|data[offset+3]; offset+=4;
        if(v&0x80000000u) return fail(ConfigurationError::malformed); // Deliberate strict negative-length policy.
        n=v; return true;
    }
    bool payload(uint8_t type,size_t depth) {
        if(depth>=limits.depth || summary.nbt_nodes>=limits.nodes) return fail(ConfigurationError::limit);
        ++summary.nbt_nodes;
        if(depth+1>summary.nbt_depth) summary.nbt_depth=depth+1;
        switch(type) {
        case 1: return take(1);
        case 2: return take(2);
        case 3: case 5: return take(4);
        case 4: case 6: return take(8);
        case 8: return nbt_string();
        case 7: case 11: case 12: {
            size_t count=0; if(!nbt_count(count)) return false;
            if(count>4096) return fail(ConfigurationError::limit);
            const size_t width=type==7?1:(type==11?4:8);
            if(count>(size-offset)/width) return fail(ConfigurationError::truncated);
            return take(count*width);
        }
        case 9: {
            uint8_t element=0; size_t count=0;
            if(!byte(element) || !nbt_count(count)) return false;
            if(element>12 || (element==0 && count!=0)) return fail(ConfigurationError::malformed);
            if(count>256) return fail(ConfigurationError::limit);
            for(size_t i=0;i<count;++i) if(!payload(element,depth+1)) return false;
            return true;
        }
        case 10:
            for(;;) {
                uint8_t child=0; if(!byte(child)) return false;
                if(child==0) return true;
                if(child>12) return fail(ConfigurationError::malformed);
                if(!nbt_string() || !payload(child,depth+1)) return false;
            }
        default: return fail(ConfigurationError::malformed);
        }
    }
    bool registry() {
        size_t count=0; if(!protocol_string() || !this->count(count,256)) return false;
        summary.entries=count;
        for(size_t i=0;i<count;++i) {
            uint8_t present=0;
            if(!protocol_string() || !byte(present)) return false;
            if(present>1) return fail(ConfigurationError::malformed);
            if(!present) { ++summary.nbt_absent; continue; }
            ++summary.nbt_present;
            uint8_t root=0; if(!byte(root)) return false;
            // Registry values are supported here only as nameless Compound roots.
            if(root!=10) return fail(ConfigurationError::unsupported_root);
            if(!payload(root,0)) return false;
        }
        return true;
    }
    bool tags_packet() {
        size_t registries=0; if(!count(registries,64)) return false;
        summary.tag_registries=registries;
        for(size_t i=0;i<registries;++i) {
            size_t tags=0; if(!protocol_string() || !count(tags,limits.tags-summary.tags)) return false;
            summary.tags+=tags;
            for(size_t j=0;j<tags;++j) {
                size_t ids=0; if(!protocol_string() || !count(ids,limits.tag_ids-summary.tag_ids)) return false;
                summary.tag_ids+=ids;
                for(size_t k=0;k<ids;++k) { int32_t id=0; if(!varint(id)) return false; if(id<0) return fail(ConfigurationError::malformed); }
            }
        }
        return true;
    }
};
}
inline ConfigurationError validate_configuration_data(ConfigurationKind kind,const uint8_t* data,size_t size,ConfigurationSummary& summary,ConfigurationLimits limits={}) {
    summary={};
    if(!valid_configuration_limits(limits) || size>limits.packet) return ConfigurationError::limit;
    config_detail::Scanner scanner{data,size,0,summary}; scanner.limits=limits; int32_t id=0;
    if(!scanner.varint(id)) return scanner.error;
    if(id!=(kind==ConfigurationKind::registry?7:13)) return ConfigurationError::wrong_packet;
    if(!(kind==ConfigurationKind::registry?scanner.registry():scanner.tags_packet())) return scanner.error;
    return scanner.offset==size?ConfigurationError::none:ConfigurationError::trailing;
}
// Explicit ownership/semantic gate. accept() true means data has been retained or
// processed by the owner, NOT merely discarded. Span expires on callback return.
// ready() must remain false for unresolved omitted NBT/IDs/registries. No default cache.
struct ConfigurationDataConsumer {
    virtual ~ConfigurationDataConsumer()=default;
    virtual bool accept(ConfigurationKind,const uint8_t*,size_t,const ConfigurationSummary&)=0;
    virtual bool ready() const=0;
    virtual ConfigurationLimits limits() const {return {};}
};
}
