#pragma once
#include <cstddef>
#include <cstdint>
#include <map>

namespace mc {
// Session-local shared file mapping. Only the protocol writer allocates and
// releases. Existing section locks protect the data read by preview workers.
class DiskArena {
    unsigned char* base_ = nullptr;
    size_t size_ = 0;
    std::map<size_t,size_t> free_;
public:
    DiskArena() = default;
    DiskArena(const DiskArena&) = delete;
    DiskArena& operator=(const DiskArena&) = delete;
    ~DiskArena();
    bool open(size_t size);
    void* take(size_t bytes);
    bool release(void* ptr,size_t bytes);
    bool active() const { return base_ != nullptr; }
};
}
