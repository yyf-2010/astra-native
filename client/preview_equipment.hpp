#pragma once

#include "preview_gear.hpp"
#include "item_preview.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>
#include <zlib.h>

namespace astra {
// The preview owns an independent, immutable AGE1 mapping. No simulation,
// per-actor load, profile lookup, or dependency on the other atlases.
class PreviewEquipment {
    using Entry=mc::preview_gear::Entry;
    using Meta=mc::preview_gear::Meta;
    using Dye=mc::preview_gear::Dye;
    using Role=mc::GearPart;
    struct Header {
        char magic[4];
        uint16_t protocol, stride;
        uint32_t count, parts, patches, part_bytes, payload_bytes;
        uint8_t registry_sha[32];
        uint32_t crc;
    };
    // SHA-256 of the 30 sorted <uint16 item, uint8 slot, uint64 tag> records.
    static constexpr uint8_t registry_sha[]={
        0x23,0xcb,0x30,0x63,0x85,0xf4,0x16,0x3f,0x03,0x8a,0x14,0xef,0x67,0x8f,0x35,0x44,
        0x74,0xa6,0x84,0x34,0x52,0x01,0xf8,0x6a,0x15,0x14,0xed,0x2a,0x69,0x8e,0xee,0xc0};
    static constexpr size_t max_bytes=16u<<20, max_entries=4096, max_parts=8192;
    static_assert(std::endian::native==std::endian::little);
    static_assert(sizeof(Header)==64 && offsetof(Header,crc)==60);
    static_assert(sizeof(mc::LayerPart)==844 && offsetof(mc::LayerPart,pixels)==76 &&
                  std::is_trivially_copyable_v<mc::LayerPart> && alignof(mc::LayerPart)<=4);
    static_assert(alignof(Entry)<=8 && alignof(Meta)<=8 && alignof(Dye)<=4);

    void* mapping_=MAP_FAILED;
    size_t size_=0;
    mc::preview_gear::Index index_{};

    static bool fits(unsigned slot,Role role) {
        const bool leg=role==Role::left_leg || role==Role::right_leg;
        switch (slot) {
        case 2: return leg;
        case 3: return leg || role==Role::body;
        case 4: return role==Role::body || role==Role::left_arm || role==Role::right_arm ||
                       role==Role::left_wing || role==Role::right_wing;
        case 5: return role==Role::head;
        default: return false;
        }
    }

    static bool item_alias(const mc::preview_gear::Index& index,const Entry& e) {
        // These are aliases, never independently supplied item geometry.
        // Bind each 774 item to its exact slot and the corresponding asset.
        constexpr const char* material[]={
            "leather","copper","chainmail","iron","diamond","gold","netherite"};
        const char* name=nullptr;
        if (e.key==862 && e.slot==4) name="elytra";
        else if (e.key==887 && e.slot==5) name="turtle_scute";
        else if (e.key>=954 && e.key<=981 && e.slot==5-(e.key-954)%4)
            name=material[(e.key-954)/4];
        if (!name) return false;
        const auto* asset=index.find(mc::icon_tag(name,true),e.slot);
        return asset && e.first==asset->first && e.count==asset->count;
    }

    static bool bounds(const mc::LayerPart& p,float& radius,float& vertical) {
        for (int i=0;i<3;++i) {
            const auto& a=p.axes[i];
            if (!(std::abs(p.center[i])<=2 && std::abs(p.pivot[i])<=2 &&
                  p.extent[i]>=.00001f && p.extent[i]<=1 &&
                  std::abs(a.dot(a)-1)<.002f && std::abs(a.dot(p.axes[(i+1)%3]))<.002f))
                return false;
        }
        const auto delta=p.center-p.pivot;
        const float r=std::sqrt(delta.dot(delta))+std::sqrt(p.extent.dot(p.extent));
        radius=std::max(radius,std::hypot(p.pivot.x,p.pivot.z)+r);
        vertical=std::max(vertical,std::abs(p.pivot.y-.5f)+r);
        return true;
    }

    static bool valid(const mc::preview_gear::Index& index,uint32_t patches) {
        uint32_t used=0;
        for (uint32_t i=0;i<index.part_count;++i) {
            const auto& m=index.meta[i];
            const auto& p=index.parts[i];
            if (m.reserved || m.first!=used || m.count>384 || m.count>patches-used ||
                m.role>Role::right_wing || p.head!=unsigned(m.role==Role::head)) return false;
            if (!m.count && std::none_of(p.pixels,p.pixels+384,[](uint16_t x){return x!=0;}))
                return false;
            for (unsigned j=0;j<m.count;++j) {
                const auto& d=index.dyes[used+j];
                if (d.texel>=384 || (j && index.dyes[used+j-1].texel>=d.texel)) return false;
                for (unsigned k=0;k<3;++k)
                    if (unsigned(d.fixed[k])+d.gain[k]>255) return false;
            }
            used+=m.count;
        }
        if (used!=patches) return false;

        // Identical layers may share a whole span. Reject partial overlaps,
        // unused tails, swapped body slots, invalid poses and unsorted keys.
        uint8_t spans[max_parts]{};
        uint32_t covered=0;
        for (uint32_t i=0;i<index.count;++i) {
            const auto& e=index.entries[i];
            if ((!(e.key>>63) && !item_alias(index,e)) || e.reserved || !e.count ||
                e.count>8 || e.first>=index.part_count || e.count>index.part_count-e.first)
                return false;
            if (i) {
                const auto& prev=index.entries[i-1];
                if (prev.key>e.key || (prev.key==e.key && prev.slot>=e.slot)) return false;
            }
            if (!spans[e.first]) {
                for (unsigned j=0;j<e.count;++j) {
                    if (spans[e.first+j]) return false;
                    spans[e.first+j]=j ? 255 : uint8_t(e.count);
                }
                covered+=e.count;
            } else if (spans[e.first]!=e.count) return false;
            float radius=0, vertical=0;
            unsigned roles=0;
            for (unsigned j=0;j<e.count;++j) {
                const Role role=index.meta[e.first+j].role;
                const unsigned mask=1u<<unsigned(role);
                if (!fits(e.slot,role) || (role==Role::head ? j>=2 : (roles&mask)!=0) ||
                    !bounds(index.parts[e.first+j],radius,vertical)) return false;
                roles|=mask;
            }
            if (!(std::abs(radius-e.radius)<.00001f && std::abs(vertical-e.vertical)<.00001f))
                return false;
        }
        return covered==index.part_count;
    }

    bool parse() {
        Header h{};
        const auto* base=static_cast<const unsigned char*>(mapping_);
        std::memcpy(&h,base,sizeof(h));
        if (std::memcmp(h.magic,"AGE1",4) || h.protocol!=774 || h.stride!=sizeof(Entry) ||
            h.part_bytes!=sizeof(mc::LayerPart) || !h.count || h.count>max_entries ||
            !h.parts || h.parts>max_parts || h.patches>384u*h.parts ||
            std::memcmp(h.registry_sha,registry_sha,sizeof(registry_sha))) return false;
        const size_t meta=sizeof(h)+h.count*sizeof(Entry);
        const size_t parts=meta+h.parts*sizeof(Meta);
        const size_t dyes=parts+h.parts*sizeof(mc::LayerPart);
        if (size_!=sizeof(h)+size_t(h.payload_bytes) || size_!=dyes+h.patches*sizeof(Dye))
            return false;
        const auto crc=crc32(0,base,offsetof(Header,crc));
        if (crc32(crc,base+sizeof(h),h.payload_bytes)!=h.crc) return false;
        index_={reinterpret_cast<const Entry*>(base+sizeof(h)),
                reinterpret_cast<const Meta*>(base+meta),
                reinterpret_cast<const mc::LayerPart*>(base+parts),
                reinterpret_cast<const Dye*>(base+dyes),h.count,h.parts};
        return valid(index_,h.patches);
    }

public:
    PreviewEquipment()=default;
    PreviewEquipment(const PreviewEquipment&)=delete;
    PreviewEquipment& operator=(const PreviewEquipment&)=delete;
    ~PreviewEquipment() { release(); }

    void release() {
        if (mc::preview_gear::active==&index_) mc::preview_gear::active=nullptr;
        index_={};
        if (mapping_!=MAP_FAILED) munmap(mapping_,size_);
        mapping_=MAP_FAILED;
        size_=0;
    }

    unsigned load(int root_fd) {
        release();
        struct stat st{};
        if (root_fd<0 || fstat(root_fd,&st) || !S_ISDIR(st.st_mode) ||
            st.st_uid!=geteuid() || (st.st_mode&077)) return 0;
        const int fd=openat(root_fd,"equipment.age1",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
        if (fd<0) return 0;
        if (!fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_uid==geteuid() &&
            (st.st_mode&0400) && !(st.st_mode&07177) && st.st_nlink==1 &&
            st.st_size>=off_t(sizeof(Header)) && st.st_size<=off_t(max_bytes)) {
            size_=size_t(st.st_size);
            mapping_=mmap(nullptr,size_,PROT_READ,MAP_PRIVATE,fd,0);
        }
        close(fd);
        if (mapping_==MAP_FAILED || !parse()) {
            release();
            return 0;
        }
        mc::preview_gear::active=&index_;
        return index_.count;
    }
};
} // namespace astra
