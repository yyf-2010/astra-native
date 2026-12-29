#pragma once
#include "fauna.hpp"
#include "entities.hpp"
#include "preview_layers.hpp"
#include "preview_icons.hpp"
#include "preview_blocks.hpp"
#include "preview_variants.hpp"
#include "preview_actor_ids.hpp"
#include "preview_equipment.hpp"
#include "block_decorations.hpp"
#include <bit>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace astra {
// The P4 mob_store.cpp MOB1 format. Only the preview thread and its
// synchronous draw workers use animal_skin. Simulation needs no atlas.
class PreviewSkins {
    struct Bank {
        uint32_t generation, checksum;
        uint16_t pixels[4*6*64];
    };
    static_assert(sizeof(Bank)==3080 && mc::animal_skin_count<=36);
    static_assert(std::endian::native==std::endian::little);
    std::unique_ptr<Bank> loaded_[mc::animal_skin_count];
    std::unique_ptr<mc::PlayerSkin> players_[128];
    PreviewLayers layers_;
    PreviewIcons icons_;
    unsigned from_pack_=0;
    PreviewBlocks blocks_;
    PreviewBlocks objects_;
    PreviewVariants variants_;
    PreviewActorIds actor_ids_;
    PreviewEquipment equipment_;

    struct File {
        int fd=-1;
        File()=default;
        File(const File&)=delete;
        File& operator=(const File&)=delete;
        ~File() { if (fd>=0) close(fd); }

        bool directory(int parent,const char* name,bool strict=true) {
            fd=openat(parent,name,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_DIRECTORY);
            struct stat st{};
            if (fd>=0 && !fstat(fd,&st) && S_ISDIR(st.st_mode) && st.st_uid==geteuid() &&
                (strict ? (st.st_mode&07777)==0700 : !(st.st_mode&077))) return true;
            if (fd>=0) close(fd);
            fd=-1;
            return false;
        }
        bool open_root() {
            const char* path=std::getenv("ASTRA_PACK_DIR");
            if (!path || *path!='/') return false;
            std::string name(path);
            while (name.size()>1 && name.back()=='/') name.pop_back();
            if (name.ends_with("/.") || name.ends_with("/..")) return false;
            return directory(AT_FDCWD,name.c_str(),false);
        }
        // Pass the checked descriptor directly to the decoder. Only ENOENT
        // is allowed for an optional companion.
        bool asset(int parent,const char* name,bool optional=false) {
            fd=openat(parent,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
            if (fd<0) return optional && errno==ENOENT;
            struct stat st{};
            if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_uid!=geteuid() || st.st_nlink!=1)
                return false;
            const auto mode=st.st_mode&07777;
            return mode==0600 || mode==0400;
        }
    };

    static bool valid_bank(std::string_view bank) {
        if (bank=="base") return true;
        if (bank.size()!=64) return false;
        for (char c:bank)
            if (!(c>='0' && c<='9') && !(c>='a' && c<='f')) return false;
        return true;
    }
    void release_dynamic() {
        from_pack_=0;
        objects_.release();
        icons_.release();
        blocks_.release();
        variants_.release_faces();
        equipment_.release();
    }
    unsigned load_items(int dir) {
        File icons,hd,objects,icon_motion,object_motion;
        if (!icons.asset(dir,"icons.ai1") || !hd.asset(dir,"icons.hd1") ||
            !objects.asset(dir,"objects.abq",true) || !icon_motion.asset(dir,"icons.aba",true) ||
            !object_motion.asset(dir,"objects.aba",true) || (objects.fd<0 && object_motion.fd>=0))
            return 0;
        if (!icons_.load_bank(icons.fd,hd.fd,icon_motion.fd)) return 0;
        if (objects.fd<0) return 1;
        if (objects_.load_bank(objects.fd,object_motion.fd,unsigned(mc::preview_icon_count),icons_.checksum()))
            return 2;
        icons_.release();
        return 0;
    }
    unsigned load_blocks(int dir) {
        File blocks,motion;
        return blocks.asset(dir,"blocks.abq") && motion.asset(dir,"blocks.aba",true) &&
               blocks_.load_bank(blocks.fd,motion.fd);
    }
    unsigned load_dynamic(int root,std::string_view bank) {
        File banks,base,delta;
        if (!banks.directory(root,"BANK1")) return 0;
        base.directory(banks.fd,"base");
        if (bank!="base") delta.directory(banks.fd,std::string(bank).c_str());
        // Each decoder either publishes its entire group or releases it on
        // failure. Never borrow a companion from another group or the old root.
        auto select=[&](unsigned bit,auto load_group) -> unsigned {
            if (delta.fd>=0) {
                if (auto n=load_group(delta.fd)) {
                    from_pack_|=bit;
                    if (bit==1 && n==2) from_pack_|=16;
                    return n;
                }
            }
            return base.fd>=0 ? load_group(base.fd) : 0;
        };
        unsigned count=select(1,[&](int dir){ return load_items(dir); });
        count+=select(2,[&](int dir){ return load_blocks(dir); });
        count+=select(4,[&](int dir){ return unsigned(equipment_.load(dir)!=0); });
        count+=select(8,[&](int dir){ return unsigned(variants_.load_faces(dir)!=0); });
        return count;
    }

    static bool read_bank(int dir, const char* file, Bank& out) {
        const int fd=openat(dir,file,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
        if (fd<0) return false;
        struct stat st{};
        const bool ok=!fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_size==sizeof(out) &&
                      read(fd,&out,sizeof(out))==sizeof(out);
        close(fd);
        return ok && out.generation &&
               crc32(0,reinterpret_cast<const Bytef*>(out.pixels),sizeof(out.pixels))==out.checksum;
    }

public:
    static constexpr size_t player_bytes = 8+1+4+sizeof(mc::PlayerSkin::pixels);
    bool player(const uint8_t* data, size_t size) {
        if (size!=player_bytes || data[8]>1) return false;
        uint64_t key=0;
        uint32_t crc=0;
        std::memcpy(&key,data,8);
        std::memcpy(&crc,data+9,4);
        if (!key || crc!=crc32(0,data+13,size-13)) return false;
        const size_t first=mc::skin_bucket(key);
        size_t slot=first;
        for (size_t i=0;i<128;++i) {
            const auto index=(first+i)&127;
            if (!players_[index] || players_[index]->key==key) { slot=index; break; }
        }
        auto next=std::unique_ptr<mc::PlayerSkin>(new(std::nothrow) mc::PlayerSkin);
        if (!next) return false;
        next->key=key;
        next->slim=data[8]!=0;
        std::memcpy(next->pixels,data+13,sizeof(next->pixels));
        // Called between synchronous frames, never during a render.
        mc::player_skins[slot].store(next.get());
        players_[slot]=std::move(next);
        return true;
    }
    ~PreviewSkins() { release(); }
    unsigned from_pack() const { return from_pack_; }
    void release() {
        layers_.release();
        release_dynamic();
        variants_.release_meshes();
        if (mc::preview_actor_index.data==&actor_ids_) mc::preview_actor_index={};
        actor_ids_.release();
        for (size_t i=0;i<128;++i) {
            if (!players_[i]) continue;
            mc::player_skins[i].store(nullptr);
            players_[i].reset();
        }
        for (int i=0; i<mc::animal_skin_count; ++i) {
            if (!loaded_[i]) continue;
            mc::animal_skin[i]=nullptr;
            loaded_[i].reset();
        }
    }
    // Between synchronous frames only. An invalid selector leaves the current
    // frame resources untouched. A valid one replaces every dynamic group,
    // falling back to base, then disabling any group unavailable in both.
    // Counts icons, objects, blocks, equipment and variant faces (0..5).
    unsigned switch_bank(std::string_view bank) {
        if (!valid_bank(bank)) return 0;
        release_dynamic();
        File root;
        return root.open_root() ? load_dynamic(root.fd,bank) : 0;
    }
    // Full initialization. Empty selects the legacy flat directory.
    unsigned load(std::string_view bank={}) {
        if (!bank.empty() && !valid_bank(bank)) return 0;
        release();
        File directory;
        if (!directory.open_root()) return 0;
        const int root=directory.fd;
        unsigned count=layers_.load(root);
        if (bank.empty()) {
            if (icons_.load(root)) {
                ++count;
                if (objects_.load(root,unsigned(mc::preview_icon_count),icons_.checksum())) ++count;
            }
            if (blocks_.load(root)) ++count;
            if (variants_.load(root)) ++count;
            if (equipment_.load(root)) ++count;
        } else {
            if (variants_.load_meshes(root)) ++count;
            count+=load_dynamic(root,bank);
        }
        if (actor_ids_.load(root)) {
            mc::preview_actor_index={&actor_ids_,[](const void* data,uint64_t key,bool state){
                const auto* ids=static_cast<const PreviewActorIds*>(data);
                return state ? ids->state(key) : ids->entity(key);
            }};
            ++count;
        }
        File mob;
        if (bank.empty()) mob.fd=openat(root,"MOB1",O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_DIRECTORY);
        else mob.directory(root,"MOB1");
        if (mob.fd<0) return count;
        for (int i=0; i<mc::animal_skin_count; ++i) {
            char file[]="0A.565";
            file[0]="0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"[i];
            Bank a,b;
            const Bank* chosen=read_bank(mob.fd,file,a) ? &a : nullptr;
            file[1]='B';
            if (read_bank(mob.fd,file,b) && (!chosen || b.generation>chosen->generation)) chosen=&b;
            if (!chosen) continue;
            loaded_[i].reset(new(std::nothrow) Bank(*chosen));
            if (loaded_[i]) {
                mc::animal_skin[i]=loaded_[i]->pixels;
                ++count;
            }
        }
        return count;
    }
};
} // namespace astra
