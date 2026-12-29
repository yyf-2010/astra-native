#pragma once

#include "mob_variants.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <new>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <zlib.h>

namespace astra {
// AMV1 native face banks and optional AVL1 imported meshes are independent.
// Only the preview owner maps them. No loader or file operations run per mob.
class PreviewVariants {
    using Entry=mc::mob_variants::Entry;
    using Index=mc::mob_variants::Index;
    struct Header {
        char magic[4];
        uint16_t protocol, stride;
        uint32_t count, banks, bank_bytes, flags, order_words, crc;
    };
    static constexpr size_t bank_bytes=mc::mob_variants::bank_words*sizeof(uint16_t);
    static constexpr unsigned max_entries=mc::mob_variants::max_entries;
    static_assert(std::endian::native==std::endian::little);
    static_assert(sizeof(Header)==32 && offsetof(Header,crc)==28 && bank_bytes==3072);
    static_assert(sizeof(Header)%16==0 && sizeof(Entry)%16==0 && bank_bytes%16==0);

    struct Mapping {
        void* data=MAP_FAILED;
        size_t size=0;
        Header header{};
        const unsigned char* records=nullptr;
        const uint16_t* order=nullptr;
        const unsigned char* pixels=nullptr;

        void reset() {
            if (data!=MAP_FAILED) munmap(data,size);
            *this={};
        }
        void after_validation() const {
#ifdef __linux__
            // CRC verification touched the entire read-only file. Keep the
            // mapping but let inactive texture pages fault back on demand.
            if (data!=MAP_FAILED) (void)madvise(data,size,MADV_DONTNEED);
#endif
        }
        bool load(int root, const char* file, const char* signature, size_t bytes,
                  unsigned max_banks, unsigned max_order=0, unsigned max_records=max_entries) {
            const int fd=openat(root,file,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
            if (fd<0) return false;
            const size_t limit=sizeof(Header)+sizeof(Entry)*max_records+bytes*max_banks+
                               sizeof(uint16_t)*max_order;
            struct stat st{};
            if (!fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_uid==geteuid() &&
                (st.st_mode&0400) && !(st.st_mode&07177) && st.st_nlink==1 &&
                st.st_size>=off_t(sizeof(Header)+sizeof(Entry)+bytes) && st.st_size<=off_t(limit)) {
                size=size_t(st.st_size);
                data=mmap(nullptr,size,PROT_READ,MAP_PRIVATE,fd,0);
            }
            close(fd);
            if (data==MAP_FAILED) return false;
            const auto* base=static_cast<const unsigned char*>(data);
            std::memcpy(&header,base,sizeof(header));
            const Header& h=header;
            if (std::memcmp(h.magic,signature,4) || h.protocol!=774 || h.stride!=sizeof(Entry) ||
                !h.count || h.count>max_records || !h.banks || h.banks>max_banks ||
                h.bank_bytes!=bytes || h.order_words>max_order ||
                h.flags!=uint32_t(h.order_words!=0)) return false;
            const size_t end=sizeof(Header)+sizeof(Entry)*h.count;
            const size_t words_end=end+sizeof(uint16_t)*h.order_words;
            const size_t offset=(words_end+15)&~size_t(15);
            if (size!=offset+bytes*h.banks || reinterpret_cast<uintptr_t>(base+offset)%16)
                return false;
            for (size_t i=words_end;i<offset;++i)
                if (base[i]) return false;
            records=base+sizeof(Header);
            order=reinterpret_cast<const uint16_t*>(base+end);
            pixels=base+offset;
            const auto crc=crc32(0,base,offsetof(Header,crc));
            return crc32(crc,records,unsigned(size-sizeof(Header)))==h.crc;
        }
    };
    Mapping faces_;
    Index index_{};

    unsigned parse_faces(int root) {
        if (!faces_.load(root,"variants.amv1","AMV1",bank_bytes,max_entries)) return 0;
        const auto& h=faces_.header;
        if (h.banks>h.count) return 0;
        Index next{};
        next.records=faces_.records;
        next.pixels=reinterpret_cast<const uint16_t*>(faces_.pixels);
        next.banks=h.banks;
        Entry prev{};
        unsigned used=0, first_bank=0;
        for (unsigned i=0;i<h.count;++i) {
            const Entry e=next.at(i);
            if (!i || prev.entity!=e.entity) first_bank=used;
            // Strict ordering and dense bank numbers in first-use order
            // prevent aliases to another species, unused tails and holes.
            if (!mc::mob_variants::valid(e) || e.bank>=h.banks || e.bank>used || e.bank<first_bank ||
                (i && (prev.entity>e.entity || (prev.entity==e.entity &&
                    mc::mob_variants::key(prev.meta)>=mc::mob_variants::key(e.meta))))) return 0;
            if (e.bank==used) ++used;
            ++next.first[e.entity+1];
            prev=e;
        }
        if (used!=h.banks) return 0;
        for (unsigned i=0;i<mc::mob_variants::entity_count;++i)
            next.first[i+1]=uint16_t(next.first[i+1]+next.first[i]);
        index_=next;
        mc::mob_variants::active=&index_;
        return h.count;
    }

#ifdef ASTRA_RENDER_SCALE
    using Layer=mc::mob_variants::Layer;
    struct MeshRecord {
        uint16_t entity, variant, count, reserved;
        uint32_t first, order;
    };
    static_assert(sizeof(MeshRecord)==sizeof(Entry) && offsetof(MeshRecord,first)==8 &&
                  offsetof(MeshRecord,order)==12);
    static_assert(sizeof(mc::LayerPart)==844 && alignof(mc::LayerPart)<=4);
    static_assert(offsetof(mc::LayerPart,head)==72 && offsetof(mc::LayerPart,pixels)==76 &&
                  std::is_trivially_copyable_v<mc::LayerPart>);
    Mapping meshes_;
    std::unique_ptr<Layer[]> layers_;

    static bool bounds(const mc::LayerPart& part, mc::EntityLayer& layer) {
        if (part.head>1) return false;
        for (unsigned i=0;i<3;++i) {
            const auto& axis=part.axes[i];
            if (!(std::abs(part.center[i])<=4 && std::abs(part.pivot[i])<=4 &&
                  part.extent[i]>=.000009f && part.extent[i]<=4 &&
                  std::abs(axis.dot(axis)-1)<.002f &&
                  std::abs(axis.dot(part.axes[(i+1)%3]))<.002f)) return false;
        }
        const auto pivot=part.head ? part.pivot : part.center;
        const auto delta=part.center-pivot;
        const float r=std::sqrt(delta.dot(delta))+std::sqrt(part.extent.dot(part.extent));
        layer.radius=std::max(layer.radius,std::hypot(pivot.x,pivot.z)+r);
        layer.vertical=std::max(layer.vertical,std::abs(pivot.y-.5f)+r);
        return true;
    }

    unsigned parse_meshes(int root) {
        if (!meshes_.load(root,"variants.avl1","AVL1",sizeof(mc::LayerPart),
                          mc::mob_variants::max_layer_parts,mc::mob_variants::max_order_words,
                          mc::mob_variants::max_layer_entries)) return 0;
        const auto& h=meshes_.header;
        if (h.order_words>h.count*96) return 0;
        auto table=std::unique_ptr<Layer[]>(new(std::nothrow) Layer[h.count]);
        if (!table) return 0;
        unsigned first=0, pool=0, words=0, total=0;
        for (unsigned i=0;i<h.count;++i) {
            MeshRecord e;
            std::memcpy(&e,meshes_.records+size_t(i)*sizeof(e),sizeof(e));
            const uint32_t key=(uint32_t(e.entity)<<16)|e.variant;
            if (e.reserved || !mc::mob_variants::valid_layer(e.entity,e.variant) ||
                (i && table[i-1].key>=key) || !e.count || e.count>96 || e.first>=h.banks)
                return 0;
            total+=e.count;
            if (total>mc::mob_variants::max_layer_parts) return 0;
            if (!i || (table[i-1].key>>16)!=e.entity) pool=first;
            const auto* parts=reinterpret_cast<const mc::LayerPart*>(meshes_.pixels)+e.first;
            mc::EntityLayer layer{parts,e.count};
            const bool indexed=h.flags && mc::mob_variants::pooled(e.entity);
            if (indexed) {
                // Part numbers are relative to this species' pool. Dense
                // first-use order excludes holes and cross-species aliases.
                if (e.first!=pool || e.order!=words+1 || e.count>h.order_words-words) return 0;
                const auto* order=meshes_.order+words;
                for (unsigned p=0;p<e.count;++p) {
                    const unsigned index=order[p];
                    if (pool+index>first || pool+index>=h.banks || !bounds(parts[index],layer))
                        return 0;
                    if (pool+index==first) ++first;
                }
                layer.order=order;
                words+=e.count;
            } else {
                if (e.order || e.first!=first || e.count>h.banks-first) return 0;
                for (unsigned p=0;p<e.count;++p)
                    if (!bounds(parts[p],layer)) return 0;
                first+=e.count;
            }
            table[i]={key,layer};
        }
        if (first!=h.banks || words!=h.order_words) return 0;
        layers_=std::move(table);
        mc::mob_variants::layers={layers_.get(),h.count};
        return h.count;
    }
#endif

    friend class PreviewSkins;
    void release_faces() {
        if (mc::mob_variants::active==&index_) mc::mob_variants::active=nullptr;
        index_={};
        faces_.reset();
    }
    void release_meshes() {
#ifdef ASTRA_RENDER_SCALE
        if (mc::mob_variants::layers.entries==layers_.get()) mc::mob_variants::layers={};
        layers_.reset();
        meshes_.reset();
#endif
    }
    unsigned load_faces(int root) {
        release_faces();
        const unsigned count=parse_faces(root);
        if (!count) faces_.reset();
        else faces_.after_validation();
        return count;
    }
    // AVL1 belongs to the static root. Only called after a full release.
    unsigned load_meshes(int root) {
#ifdef ASTRA_RENDER_SCALE
        const unsigned count=parse_meshes(root);
        if (!count) meshes_.reset();
        else meshes_.after_validation();
        return count;
#else
        (void)root;
        return 0;
#endif
    }

public:
    PreviewVariants()=default;
    PreviewVariants(const PreviewVariants&)=delete;
    PreviewVariants& operator=(const PreviewVariants&)=delete;
    ~PreviewVariants() { release(); }

    void release() {
        release_faces();
        release_meshes();
    }

    unsigned load(int root) {
        release();
        struct stat st{};
        if (root<0 || fstat(root,&st) || !S_ISDIR(st.st_mode) ||
            st.st_uid!=geteuid() || (st.st_mode&077)) return 0;
        return load_faces(root)+load_meshes(root);
    }
};
} // namespace astra
