#pragma once
#include "block_motion.hpp"
#include <algorithm>
#include <bit>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace astra {
class PreviewMotion final : public mc::BlockMotion {
    struct Header {
        char magic[4];
        uint16_t protocol, edge;
        uint32_t base_crc, textures, count, steps, tiles, crc;
    };
    struct Track {
        uint32_t slot, first;
        uint16_t count, blend;
        uint32_t period;
    };
    struct Step { uint32_t end; uint16_t tile, reserved; };
    static_assert(sizeof(Header)==32 && sizeof(Track)==16 && sizeof(Step)==8);
    static_assert(std::endian::native==std::endian::little);

    struct Cursor : Binding {
        std::unique_ptr<Tile> mixed;
        uint32_t index=UINT32_MAX, fraction=0;
    };
    void* mapping_=MAP_FAILED;
    size_t length_=0;
    const Track* tracks_=nullptr;
    const Step* steps_=nullptr;
    const Tile* tiles_=nullptr;
    std::unique_ptr<Cursor[]> cursors_;
    std::unique_ptr<Binding*[]> index_;
    unsigned count_=0;
    uint64_t previous_=UINT64_MAX;
    mutable std::mutex first_sample_;

    static void interpolate(Tile& dst,const Tile& a,const Tile& b,unsigned t) {
        for (int i=0;i<256;++i) {
            const auto mix=[t](unsigned l,unsigned r){ return (l*(32-t)+r*t+16)>>5; };
            const unsigned l=a.pixels[i],r=b.pixels[i];
            dst.pixels[i]=uint16_t((mix(l>>11,r>>11)<<11) |
                (mix((l>>5)&63,(r>>5)&63)<<5) | mix(l&31,r&31));
            dst.alpha[i]=uint8_t(mix(a.alpha[i],b.alpha[i]));
        }
    }
    bool parse(uint32_t crc,unsigned textures) {
        const auto* base=static_cast<const uint8_t*>(mapping_);
        Header h;
        std::memcpy(&h,base,sizeof(h));
        if (std::memcmp(h.magic,"ABA1",4) || h.protocol!=774 || h.edge!=16 ||
            h.base_crc!=crc || h.textures!=textures || !textures || textures>65535 ||
            !h.count || h.count>1024 || !h.steps || h.steps>65536 || !h.tiles || h.tiles>8192 ||
            sizeof(h)+h.count*sizeof(Track)+h.steps*sizeof(Step)+h.tiles*sizeof(Tile)!=length_)
            return false;
        const auto checksum=crc32(0,base,sizeof(h)-4);
        if (h.crc!=crc32(checksum,base+sizeof(h),unsigned(length_-sizeof(h)))) return false;
        tracks_=reinterpret_cast<const Track*>(base+sizeof(h));
        steps_=reinterpret_cast<const Step*>(tracks_+h.count);
        tiles_=reinterpret_cast<const Tile*>(steps_+h.steps);
        index_.reset(new(std::nothrow) Binding*[textures+4]{});
        cursors_.reset(new(std::nothrow) Cursor[h.count]);
        if (!cursors_ || !index_) return false;
        unsigned position=0;
        for (unsigned i=0;i<h.count;++i) {
            const auto& track=tracks_[i];
            if (track.slot>=textures+4 || index_[track.slot] || track.first!=position ||
                track.blend>1 || !track.count || track.count>2048 ||
                track.count>h.steps-position) return false;
            uint32_t last=0;
            for (unsigned j=0;j<track.count;++j) {
                const auto& step=steps_[position++];
                if (step.reserved || step.tile>=h.tiles || step.end<=last || step.end-last>65535)
                    return false;
                last=step.end;
            }
            if (last!=track.period) return false;
            if (track.blend) {
                cursors_[i].mixed.reset(new(std::nothrow) Tile);
                if (!cursors_[i].mixed) return false;
            }
            index_[track.slot]=&cursors_[i];
        }
        if (position!=h.steps) return false;
        count_=h.count;
        slots=index_.get();
        base_count=textures;
        advance(0);
        return true;
    }
public:
    PreviewMotion()=default;
    PreviewMotion(const PreviewMotion&)=delete;
    PreviewMotion& operator=(const PreviewMotion&)=delete;
    ~PreviewMotion() override { release(); }

    void release() {
        if (mc::preview_motion==this) mc::preview_motion=nullptr;
        if (mc::object_motion==this) mc::object_motion=nullptr;
        if (mc::icon_motion==this) mc::icon_motion=nullptr;
        slots=nullptr;
        first_water[0]=first_water[1]=nullptr;
        base_count=count_=0;
        previous_=UINT64_MAX;
        index_.reset();
        cursors_.reset();
        if (mapping_!=MAP_FAILED) munmap(mapping_,length_);
        mapping_=MAP_FAILED;
        length_=0;
        tracks_=nullptr;
        steps_=nullptr;
        tiles_=nullptr;
    }
    enum class Target { Terrain, Object, Icon };
    bool load(int root,uint32_t crc,unsigned textures,Target target=Target::Terrain) {
        const auto* file=target==Target::Terrain ? "blocks.aba" :
                        target==Target::Object ? "objects.aba" : "icons.aba";
        const int fd=openat(root,file,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
        const bool ok=load_file(fd,crc,textures,target);
        if (fd>=0) close(fd);
        return ok;
    }

private:
    friend class PreviewBlocks;
    friend class PreviewIcons;
    bool load_file(int fd,uint32_t crc,unsigned textures,Target target) {
        release();
        if (fd<0) return false;
        struct stat st{};
        if (!fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_uid==geteuid() && !(st.st_mode&077) &&
            st.st_size>=off_t(sizeof(Header)) && st.st_size<=off_t(8u<<20)) {
            length_=size_t(st.st_size);
            mapping_=mmap(nullptr,length_,PROT_READ,MAP_PRIVATE,fd,0);
        }
        if (mapping_==MAP_FAILED || !parse(crc,textures)) release();
        else {
            if (target==Target::Terrain) {
                remember_water();
                mc::preview_motion=this;
            }
            else {
                // Only walk validated steps. Honour the pack's playback order,
                // including a deliberate nonzero start frame. An invisible
                // lead-in must not make the entire static accessory disappear.
                for (unsigned i=0;i<count_;++i) {
                    auto& c=cursors_[i];
                    c.still=c.current;
                    const auto& t=tracks_[i];
                    for (unsigned j=0;j<t.count;++j) {
                        const auto& tile=tiles_[steps_[t.first+j].tile];
                        const auto any=[](const auto& plane) {
                            return std::any_of(plane,plane+256,[](auto v){return v!=0;});
                        };
                        if (target==Target::Icon ? any(tile.pixels) : any(tile.alpha)) {
                            c.still=&tile;
                            break;
                        }
                    }
                }
                if (target==Target::Object) mc::object_motion=this;
                else mc::icon_motion=this;
            }
#if defined(__linux__)
            madvise(mapping_,length_,MADV_DONTNEED);
#endif
        }
        return count_!=0;
    }

    bool seek(unsigned i,uint64_t tick) const {
        const auto& t=tracks_[i];
        auto& c=cursors_[i];
        const unsigned now=unsigned(tick%t.period);
        const auto* seq=steps_+t.first;
        const auto* s=std::upper_bound(seq,seq+t.count,now,
            [](unsigned value,const Step& item){ return value<item.end; });
        const auto index=unsigned(s-seq);
        const auto last=index ? s[-1].end : 0;
        const unsigned frac=t.blend ? 32u*(now-last)/(s->end-last) : 0;
        if (c.index==index && c.fraction==frac) return false;
        c.index=index;
        c.fraction=frac;
        c.current=&tiles_[s->tile];
        if (frac) {
            const auto& next=seq[index+1==t.count ? 0 : index+1];
            interpolate(*c.mixed,*c.current,tiles_[next.tile],frac);
            c.current=c.mixed.get();
        }
        return true;
    }
    void activate(Binding& track) const override {
        if (!track.still) return BlockMotion::activate(track);
        // Two overlay workers can encounter the same drop for the first
        // time. Publish an up-to-date frame only after blending has finished.
        std::lock_guard lock(first_sample_);
        if (track.visible.load(std::memory_order_relaxed)) return;
        seek(unsigned(&static_cast<Cursor&>(track)-cursors_.get()),previous_);
        BlockMotion::activate(track);
    }

public:
    void begin_draw() override {
        for (unsigned i=0;i<count_;++i)
            cursors_[i].visible.store(false,std::memory_order_relaxed);
    }
    bool advance(uint64_t tick) override {
        if (tick==previous_) return false;
        previous_=tick;
        bool changed=false;
        for (unsigned i=0;i<count_;++i) {
            auto& c=cursors_[i];
            const bool visible=c.visible.load(std::memory_order_relaxed);
            if (c.still && !visible) continue;
            if (seek(i,tick)) changed|=visible;
        }
        return changed;
    }
};
} // namespace astra
