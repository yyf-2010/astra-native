#include "disk_arena.hpp"
#include <algorithm>
#include <cstdlib>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

namespace mc {
DiskArena::~DiskArena() {
    if (base_) munmap(base_,size_);
}
bool DiskArena::open(size_t size) {
    const char* dir = std::getenv("ASTRA_PACK_DIR");
    struct stat st{};
    if (!dir || dir[0]!='/' || !size || base_ || lstat(dir,&st) || !S_ISDIR(st.st_mode) ||
        st.st_uid!=geteuid() || (st.st_mode&077)) return false;
    std::string path=std::string(dir)+"/terrain.XXXXXX";
    int fd=mkstemp(path.data());
    if (fd<0) return false;
    // No stale world can survive a crash or be loaded for another account.
    bool ok=unlink(path.c_str())==0;
#ifdef __linux__
    if (ok) ok=posix_fallocate(fd,0,size)==0;
#else
    static const unsigned char zero[65536]{};
    size_t written=0;
    while (ok && written<size) {
        auto n=write(fd,zero,std::min(sizeof(zero),size-written));
        if (n<=0) ok=false;
        else written+=size_t(n);
    }
#endif
    void* p=ok?mmap(nullptr,size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0):MAP_FAILED;
    close(fd);
    if (p==MAP_FAILED) return false;
    base_=static_cast<unsigned char*>(p);
    size_=size;
    free_[0]=size;
    return true;
}
void* DiskArena::take(size_t n) {
    if (!base_ || !n) return nullptr;
    n=(n+15)&~size_t(15);
    for (auto it=free_.begin();it!=free_.end();++it) {
        if (it->second<n) continue;
        auto offset=it->first, tail=it->second-n;
        free_.erase(it);
        if (tail) free_[offset+n]=tail;
        return base_+offset;
    }
    return nullptr;
}
bool DiskArena::release(void* p,size_t n) {
    if (!base_) return false;
    size_t offset=reinterpret_cast<uintptr_t>(p)-reinterpret_cast<uintptr_t>(base_);
    if (offset>=size_) return false;
    n=(n+15)&~size_t(15);
    auto next=free_.lower_bound(offset);
    if (next!=free_.end() && offset+n==next->first) {
        n+=next->second;
        next=free_.erase(next);
    }
    if (next!=free_.begin()) {
        auto before=std::prev(next);
        if (before->first+before->second==offset) {
            before->second+=n;
            return true;
        }
    }
    free_.emplace_hint(next,offset,n);
    return true;
}
}
