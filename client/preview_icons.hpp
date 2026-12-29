#pragma once
#include "preview_limits.hpp"
#include "item_preview.hpp"
#include "preview_motion.hpp"
#include <bit>
#include <cerrno>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace astra {
// Only the synchronous renderer needs the P4 item atlas. Bounded local
// reads and zero I/O on the network thread, even for a full inventory.
class PreviewIcons {
    mc::Buffer records_,detail_;
    std::unique_ptr<mc::ItemCache[]> table_;
    uint32_t checksum_=0;
    PreviewMotion motion_;

    static bool read_all(int fd,void* buffer,size_t length) {
        auto* data=static_cast<uint8_t*>(buffer);
        while (length) {
            const auto n=read(fd,data,length);
            if (n<0 && errno==EINTR) continue;
            if (n<=0) return false;
            data+=n;
            length-=size_t(n);
        }
        return true;
    }
    bool details(int fd,uint32_t base_crc) {
        struct stat st{};
        struct Header { uint32_t signature; uint16_t protocol,count; uint32_t base,crc; } h{};
        static_assert(sizeof(h)==16);
        if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_uid!=geteuid() || st.st_mode&022 ||
            !read_all(fd,&h,sizeof(h)) || h.signature!=0x31444841 || h.protocol!=774 ||
            h.count!=mc::preview_icon_count || h.base!=base_crc) return false;
        const size_t indices=2u*h.count;
        if (st.st_size<off_t(sizeof(h)+indices+512) ||
            st.st_size>off_t(sizeof(h)+indices+512u*h.count)) return false;
        const size_t bytes=size_t(st.st_size)-sizeof(h),tiles=(bytes-indices)/512;
        if ((bytes-indices)%512 || !detail_.alloc_preview(bytes) ||
            !read_all(fd,detail_.data,bytes) || crc32(0,detail_.data,unsigned(bytes))!=h.crc)
            return false;
        const auto* data=reinterpret_cast<const uint16_t*>(detail_.data);
        for (unsigned i=0;i<h.count;++i) if (data[i]>=tiles) return false;
        mc::preview_hd_tiles=data+h.count;
        mc::preview_hd_indices=data;
        return true;
    }
    bool parse(int fd) {
        static_assert(std::endian::native==std::endian::little);
        struct stat st{};
        struct Header { uint32_t signature; uint16_t protocol,count; uint32_t crc; } h{};
        static_assert(sizeof(h)==12);
        if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_uid!=geteuid() || st.st_mode&022 ||
            !read_all(fd,&h,sizeof(h)) || h.signature!=0x31434941 || h.protocol!=774 ||
            !h.count || h.count>max_preview_icons) return false;
        const size_t bytes=sizeof(mc::IconEntry)*h.count;
        if (st.st_size!=off_t(bytes+sizeof(h)) || !records_.alloc_preview(bytes) ||
            !read_all(fd,records_.data,bytes) || crc32(0,records_.data,unsigned(bytes))!=h.crc)
            return false;
        table_.reset(new(std::nothrow) mc::ItemCache[mc::texture_count]{});
        if (!table_) return false;
        const auto* entries=reinterpret_cast<const mc::IconEntry*>(records_.data);
        for (size_t i=0;i<h.count;++i) {
            const auto& e=entries[i];
            if (!e.key || e.kind>2 || !std::isfinite(e.threshold) ||
                (e.kind==2)!=bool(e.option) || (i && entries[i-1].key>e.key)) return false;
            if (!e.kind && e.key<mc::texture_count) table_[e.key].store(&e.tile);
        }
        mc::preview_icons=entries;
        mc::preview_icon_count=h.count;
        checksum_=h.crc;
        mc::item_tiles=table_.get();
        return true;
    }

    friend class PreviewSkins;
    // BANK1 always writes the AIC1/AHD1 pair. An animation may be absent,
    // but a supplied companion must match this exact atlas.
    bool load_bank(int icons,int hd,int animation) {
        release();
        if (!parse(icons) || !details(hd,checksum_) ||
            (animation>=0 && !motion_.load_file(animation,checksum_,unsigned(mc::preview_icon_count),
                                                PreviewMotion::Target::Icon))) {
            release();
            return false;
        }
        return true;
    }

public:
    uint32_t checksum() const { return checksum_; }
    ~PreviewIcons() { release(); }
    void release() {
        motion_.release();
        if (table_ && mc::item_tiles==table_.get()) {
            mc::item_tiles=nullptr;
            mc::preview_icons=nullptr;
            mc::preview_icon_count=0;
            mc::preview_hd_indices=nullptr;
            mc::preview_hd_tiles=nullptr;
        }
        table_.reset();
        checksum_=0;
        records_.reset();
        detail_.reset();
    }
    bool load(int root) {
        release();
        const int fd=openat(root,"icons.ai1",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
        if (fd<0) return false;
        const auto success=parse(fd);
        close(fd);
        if (!success) { release(); return false; }
        motion_.load(root,checksum_,unsigned(mc::preview_icon_count),PreviewMotion::Target::Icon);
        const int hd=openat(root,"icons.hd1",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
        if (hd>=0) {
            if (!details(hd,checksum_)) detail_.reset();
            close(hd);
        }
        return true;
    }
};
} // namespace astra
