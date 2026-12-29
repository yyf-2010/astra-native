#pragma once
#include "entity_layer.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cerrno>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace astra {
class PreviewLayers {
    std::unique_ptr<mc::LayerPart[]> parts_[256];
    static bool read_all(int fd, void* data, size_t n) {
        auto* p=static_cast<uint8_t*>(data);
        while (n) {
            const auto done=read(fd,p,n);
            if (done<0 && errno==EINTR) continue;
            if (done<=0) return false;
            p+=done;
            n-=size_t(done);
        }
        return true;
    }
    static bool validate(const mc::LayerPart& part, mc::EntityLayer& model) {
        if (part.head>1) return false;
        for (int i=0;i<3;++i) {
            if (!(std::abs(part.center[i])<=4 && std::abs(part.pivot[i])<=4 &&
                  part.extent[i]>=.000009f && part.extent[i]<=4)) return false;
            const auto& axis=part.axes[i];
            if (!(std::abs(axis.dot(axis)-1)<.002f &&
                  std::abs(axis.dot(part.axes[(i+1)%3]))<.002f)) return false;
        }
        const auto pivot=part.head ? part.pivot : part.center;
        const auto d=part.center-pivot;
        const float bound=std::sqrt(d.dot(d))+std::sqrt(part.extent.dot(part.extent));
        model.radius=std::max(model.radius,std::hypot(pivot.x,pivot.z)+bound);
        model.vertical=std::max(model.vertical,std::abs(pivot.y-.5f)+bound);
        return true;
    }
    unsigned parse(int fd) {
        static_assert(std::endian::native==std::endian::little);
        struct stat st{};
        struct Header { uint32_t signature; uint16_t protocol, count; uint32_t crc; } h{};
        static_assert(sizeof(h)==12);
        if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_uid!=geteuid() ||
            (st.st_mode&022) || st.st_size<=off_t(sizeof(h)) ||
            st.st_size>off_t(2*1024*1024+sizeof(h)) ||
            !read_all(fd,&h,sizeof(h)) || h.signature!=0x31594c41 || h.protocol!=774 ||
            !h.count || h.count>157) return 0;
        size_t remaining=size_t(st.st_size)-sizeof(h);
        uint32_t crc=0;
        auto take=[&](void* dest,size_t n) {
            if (n>remaining || !read_all(fd,dest,n)) return false;
            crc=crc32(crc,static_cast<const Bytef*>(dest),unsigned(n));
            remaining-=n;
            return true;
        };
        for (unsigned n=0;n<h.count;++n) {
            uint16_t id,count;
            if (!take(&id,2) || !take(&count,2) || id>=157 || parts_[id] || !count || count>96)
                return 0;
            auto& p=parts_[id];
            p.reset(new(std::nothrow) mc::LayerPart[count]);
            if (!p || !take(p.get(),count*sizeof(mc::LayerPart))) return 0;
            mc::EntityLayer model{p.get(),count};
            for (unsigned i=0;i<count;++i) if (!validate(p[i],model)) return 0;
            mc::preview_layers[id]=model;
        }
        return !remaining && crc==h.crc ? h.count : 0;
    }

public:
    ~PreviewLayers(){ release(); }
    void release() {
        for (size_t i=0;i<256;++i) {
            if (!parts_[i]) continue;
            mc::preview_layers[i]={};
            parts_[i].reset();
        }
    }
    unsigned load(int root) {
        release();
        const int fd=openat(root,"layers.al1",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
        if (fd<0) return 0;
        const auto result=parse(fd);
        close(fd);
        if (!result) release();
        return result;
    }
};
} // namespace astra
