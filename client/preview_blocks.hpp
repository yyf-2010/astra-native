#pragma once

#include "preview_limits.hpp"
#include "block_atlas.hpp"
#include "preview_motion.hpp"
#include <bit>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace astra {
// Validate once, directly on read-only pages. A bad index must never turn a
// block state received over the wire into an out-of-bounds texture read.
class PreviewBlocks {
    using Atlas=mc::BlockAtlas;
    static constexpr size_t limit=32u<<20;
    static_assert(std::endian::native==std::endian::little);
    void* mapping_=MAP_FAILED;
    size_t size_=0;
    Atlas atlas_{};
    PreviewMotion motion_;
    std::unique_ptr<mc::ObjectAtlas::Bounds[]> bounds_;

    bool parse(unsigned icons,uint32_t checksum,Atlas::Header& h) {
        const auto* base=static_cast<const uint8_t*>(mapping_);
        size_t remaining=size_;
        mc::ObjectAtlas objects{};
        if (icons) {
            struct Prefix {
                char magic[4];
                uint16_t protocol,stride;
                uint32_t base,count,profiles,crc;
            } p;
            static_assert(sizeof(Prefix)==24);
            std::memcpy(&p,base,sizeof(p));
            if (std::memcmp(p.magic,"AOB1",4) || p.protocol!=774 || p.base!=checksum ||
                p.count!=icons || icons>max_preview_icons || !p.profiles || p.profiles>p.count ||
                p.stride!=sizeof(mc::ObjectAtlas::Profile)) return false;
            const size_t offset=sizeof(p)+p.count*4+p.stride*p.profiles;
            if (remaining<offset+sizeof(Atlas::Header) ||
                crc32(0,base+sizeof(p),unsigned(remaining-sizeof(p)))!=p.crc) return false;
            objects.poses=reinterpret_cast<const uint32_t*>(base+sizeof(p));
            objects.profiles=reinterpret_cast<const mc::ObjectAtlas::Profile*>(objects.poses+p.count);
            for (unsigned i=0;i<icons;++i) if (objects.poses[i]>=p.profiles) return false;
            for (unsigned i=0;i<p.profiles;++i)
                for (const auto& pose:objects.profiles[i].context)
                    for (const auto v:pose.v)
                        if (!std::isfinite(v) || std::abs(v)>5.001f) return false;
            base+=offset;
            remaining-=offset;
        }
        std::memcpy(&h,base,sizeof(h));
        if (std::memcmp(h.magic,"ABQ1",4) || h.protocol!=774 || h.edge!=16 ||
            !h.states || h.states>65535 || !h.models || h.models>65535 ||
            !h.textures || h.textures>65535 || !h.references || !h.quads ||
            (icons && h.states!=icons+1) || h.bytes!=remaining-sizeof(h)) return false;
        const uint64_t bytes=uint64_t(h.states)*sizeof(Atlas::State)+
            uint64_t(h.references)*sizeof(uint16_t)+uint64_t(h.models)*sizeof(Atlas::Model)+
            uint64_t(h.quads)*sizeof(Atlas::Quad)+uint64_t(h.textures)*sizeof(Atlas::Texture);
        if (h.bytes!=bytes || crc32(0,base+sizeof(h),h.bytes)!=h.crc) return false;

        Atlas a{};
        a.count=h.states;
        a.states=reinterpret_cast<const Atlas::State*>(base+sizeof(h));
        a.refs=reinterpret_cast<const uint16_t*>(a.states+h.states);
        a.models=reinterpret_cast<const Atlas::Model*>(a.refs+h.references);
        a.faces=reinterpret_cast<const Atlas::Quad*>(a.models+h.models);
        a.tiles=reinterpret_cast<const Atlas::Texture*>(a.faces+h.quads);
        size_t faces=0;
        for (unsigned i=0;i<h.models;++i) {
            const auto& m=a.models[i];
            if (m.reserved || !m.count || m.count>2048 || m.first()>h.quads ||
                m.count>h.quads-m.first()) return false;
            faces+=m.count;
        }
        for (unsigned i=0;i<h.references;++i)
            if (a.refs[i]>=h.models) return false;
        for (unsigned i=0;i<h.states;++i) {
            const auto& s=a.states[i];
            if (s.flags>2 || (s.opaque() && !s.count) || (s.hidden() && s.count) ||
                s.count>64 || s.first>h.references || s.count>h.references-s.first) return false;
            unsigned vertices=0;
            for (unsigned j=0;j<s.count;++j) vertices+=a.models[a.refs[s.first+j]].count;
            if (vertices>2048) return false;
        }
        for (unsigned i=0;i<h.quads;++i) {
            const auto& q=a.faces[i];
            if (q.tile>=h.textures || q.cull>6 || q.flags>15 ||
                (q.translucent() && !q.cutout())) return false;
            // The compiler quantizes rotations at 1/256. A fourth point can
            // differ by two rounding units, but faces must be parallelograms.
            const auto planar=[&](int16_t Atlas::Vertex::*member) {
                return std::abs(q.p[0].*member+q.p[2].*member-
                                q.p[1].*member-q.p[3].*member)<=2;
            };
            if (!planar(&Atlas::Vertex::x) || !planar(&Atlas::Vertex::y) ||
                !planar(&Atlas::Vertex::z) || !planar(&Atlas::Vertex::u) ||
                !planar(&Atlas::Vertex::v)) return false;
        }
        atlas_=a;
        if (icons) {
            // Keep even deliberately overlapping model ranges linear in file
            // size. Older banks and allocation failures retain vertex culling.
            if (h.models<=max_preview_icons && faces<=h.quads) {
                bounds_.reset(new(std::nothrow) mc::ObjectAtlas::Bounds[h.models]);
                if (bounds_) for (unsigned i=0;i<h.models;++i) {
                    const auto& m=a.models[i];
                    for (unsigned j=0;j<m.count;++j)
                        for (const auto& p:a.faces[m.first()+j].p) bounds_[i].include(p);
                }
            }
            objects.bounds=bounds_.get();
            objects.geometry=&atlas_;
            mc::preview_objects=objects;
        } else mc::preview_blocks=&atlas_;
        return true;
    }

    bool load_file(int fd,unsigned icons,uint32_t checksum,Atlas::Header& h) {
        release();
        if (fd<0) return false;
        struct stat st{};
        if (!fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_uid==geteuid() && !(st.st_mode&077) &&
            st.st_size>=off_t(sizeof(Atlas::Header)) && st.st_size<=off_t(limit)) {
            size_=size_t(st.st_size);
            mapping_=mmap(nullptr,size_,PROT_READ,MAP_PRIVATE,fd,0);
        }
        if (mapping_==MAP_FAILED || !parse(icons,checksum,h)) {
            release();
            return false;
        }
#if defined(__linux__)
        madvise(mapping_,size_,MADV_DONTNEED);
#endif
        return true;
    }
    static PreviewMotion::Target target(unsigned icons) {
        return icons ? PreviewMotion::Target::Object : PreviewMotion::Target::Terrain;
    }
    friend class PreviewSkins;
    bool load_bank(int fd,int animation,unsigned icons=0,uint32_t checksum=0) {
        Atlas::Header h{};
        if (!load_file(fd,icons,checksum,h)) return false;
        if (animation<0 || motion_.load_file(animation,h.crc,h.textures,target(icons))) return true;
        release();
        return false;
    }

public:
    PreviewBlocks()=default;
    PreviewBlocks(const PreviewBlocks&)=delete;
    PreviewBlocks& operator=(const PreviewBlocks&)=delete;
    ~PreviewBlocks() { release(); }
    void release() {
        motion_.release();
        if (mc::preview_blocks==&atlas_) mc::preview_blocks=nullptr;
        if (mc::preview_objects.geometry==&atlas_) mc::preview_objects={};
        bounds_.reset();
        atlas_={};
        if (mapping_!=MAP_FAILED) munmap(mapping_,size_);
        mapping_=MAP_FAILED;
        size_=0;
    }
    unsigned load(int root,unsigned icons=0,uint32_t checksum=0) {
        const int fd=openat(root,icons ? "objects.abq" : "blocks.abq",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
        Atlas::Header h{};
        const bool ok=load_file(fd,icons,checksum,h);
        if (fd>=0) close(fd);
        // Legacy root assets can still render without a usable companion.
        if (ok) motion_.load(root,h.crc,h.textures,target(icons));
        return atlas_.count;
    }
};
} // namespace astra
