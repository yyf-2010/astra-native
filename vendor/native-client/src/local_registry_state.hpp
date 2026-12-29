#pragma once
#include "login_fixture.hpp"
#include "local_registry_bounds.hpp"
#include <fstream>
namespace mc {
struct LocalRegistryStore final:mc::ConfigurationDataConsumer {
    struct Registry {std::string name;size_t entries;};
    std::array<Registry,64> registries{};
    std::string path;size_t bytes=0,count=0,registry_count=0,tag_ids=0;bool complete=true,tags_received=false;
    explicit LocalRegistryStore(std::string p):path(std::move(p)){}
    mc::ConfigurationLimits limits() const override{return {32768,2048,20,1024,8192};}
    bool lookup(std::string_view name,size_t& count) const {
        for(size_t i=0;i<registry_count;++i)if(registries[i].name==name){count=registries[i].entries;return true;}
        count=mc::local_builtin_registry_count(name);return count!=0;
    }
    bool accept(mc::ConfigurationKind kind,const uint8_t* p,size_t n,const mc::ConfigurationSummary& summary) override {
        if(count>=64 || n>2097152-bytes || summary.nbt_absent){complete=false;return false;}
        mc::fixture_detail::Reader r{p,n};int32_t id=0,num=0;std::string_view name;
        if(!r.integer(id))return false;
        if(kind==mc::ConfigurationKind::registry) {
            if(!r.string(name,256) || !r.integer(num) || num<0 || registry_count==64)return false;
            for(size_t i=0;i<registry_count;++i)if(registries[i].name==name)return false;
        } else {
            if(tags_received || !r.integer(num) || num<0 || num>64)return false;
            for(int32_t i=0;i<num;++i) {
                int32_t tags=0;if(!r.string(name,256) || !r.integer(tags) || tags<0)return false;
                size_t registry_size=0;if(!lookup(name,registry_size))return false;
                for(int32_t j=0;j<tags;++j) {
                    int32_t ids=0;std::string_view tag;
                    if(!r.string(tag,256)||!r.integer(ids)||ids<0)return false;
                    for(int32_t k=0;k<ids;++k) {int32_t value=0;if(!r.integer(value)||value<0||size_t(value)>=registry_size)return false;}
                }
            }
            if(!r.done())return false;
        }
        std::ofstream out(path+".config-"+std::to_string(count)+".bin",std::ios::binary);out.write(reinterpret_cast<const char*>(p),n);
        if(!out){complete=false;return false;}
        if(kind==mc::ConfigurationKind::registry) {
            registries[registry_count++]={std::string(name),size_t(num)};
        } else {tags_received=true;tag_ids=summary.tag_ids;}
        ++count;bytes+=n;return true;
    }
    // Complete on-disk wire registry data, positional ID bounds and every tag reference resolved.
    // Opaque NBT remains available in raw files; no world renderer/physics schema is claimed.
    bool ready() const override{return complete && registry_count!=0 && tags_received;}
};
}
