#pragma once
#include <cstddef>
#include <cstdlib>
#include <sys/mman.h>
#include <new>
#include <utility>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

namespace mc {
inline void* external_alloc(size_t size) {
#ifdef ESP_PLATFORM
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return std::malloc(size);
#endif
}
inline void external_free(void* p) {
#ifdef ESP_PLATFORM
    if (p) heap_caps_free(p);
#else
    std::free(p);
#endif
}
// Large preview-only buffers must leave the resident set when the last
// viewer closes. Returning them to malloc can retain multiple idle frames.
inline bool preview_mapping(size_t n) {
#if defined(ASTRA_SANITIZE) || defined(ESP_PLATFORM)
    (void)n;
    return false;
#else
    return n>=128*1024;
#endif
}
inline void* preview_alloc(size_t n) {
    if (!preview_mapping(n)) return external_alloc(n);
    void* p=mmap(nullptr,n,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    return p==MAP_FAILED ? nullptr : p;
}
inline void preview_free(void* p,size_t n) {
    if (!p) return;
    if (preview_mapping(n)) munmap(p,n);
    else external_free(p);
}
template <class T, bool Preview=false> struct External {
    T* p = nullptr;
    External() = default;
    ~External() { reset(); }
    External(const External&) = delete;
    External& operator=(const External&) = delete;
    void reset() {
        if (p) {
            p->~T();
            if constexpr (Preview) preview_free(p,sizeof(T));
            else external_free(p);
            p = nullptr;
        }
    }
    template <class... Args> bool create(Args&&... args) {
        reset();
        auto* mem = Preview ? preview_alloc(sizeof(T)) : external_alloc(sizeof(T));
        if (mem) p = new (mem) T(std::forward<Args>(args)...);
        return p != nullptr;
    }
    T* operator->() const { return p; }
    T& operator*() const { return *p; }
};
struct Buffer {
    unsigned char* data = nullptr;
    size_t size = 0;
    bool mapped = false;
    Buffer() = default;
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
    ~Buffer() { reset(); }
    Buffer(Buffer&& b) noexcept : data(b.data), size(b.size), mapped(std::exchange(b.mapped,false)) {
        b.data = nullptr;
        b.size = 0;
    }
    Buffer& operator=(Buffer&& b) noexcept {
        if (&b != this) {
            reset();
            mapped = std::exchange(b.mapped,false);
            data = b.data;
            size = b.size;
            b.data = nullptr;
            b.size = 0;
        }
        return *this;
    }
    void reset() {
        if (mapped) munmap(data,size);
        else external_free(data);
        mapped = false;
        data = nullptr;
        size = 0;
    }
    bool alloc(size_t n) {
        reset();
        if (n) data = static_cast<unsigned char*>(external_alloc(n));
        size = data ? n : 0;
        return data != nullptr;
    }
    bool alloc_preview(size_t n) {
        reset();
        if (n) data=static_cast<unsigned char*>(preview_alloc(n));
        size=data ? n : 0;
        mapped=data && preview_mapping(n);
        return data!=nullptr;
    }
};
} // namespace mc
