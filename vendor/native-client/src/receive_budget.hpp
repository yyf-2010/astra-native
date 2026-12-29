#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <algorithm>
namespace mc {
struct ReceiveLimits { size_t wire=4096, decoded=4096; };
struct ReceiveAllocator {
    virtual ~ReceiveAllocator()=default;
    virtual void* allocate(size_t) noexcept=0;
    virtual void release(void*,size_t) noexcept=0;
};
struct HeapReceiveAllocator final:ReceiveAllocator {
    void* allocate(size_t n) noexcept override {return std::malloc(n);}
    void release(void* p,size_t) noexcept override {std::free(p);}
};
// Explicit externally-owned shared ledger, single-threaded. No per-session large reserve.
class ReceiveBudget {
    ReceiveAllocator& allocator_; size_t cap_;
public:
    // Callers still choose the smaller per-session limit. The interactive
    // client admits 512 KiB on the wire plus 2 MiB inflated in external RAM.
    static constexpr size_t hard_cap=2621440;
    size_t live=0,peak=0,allocations=0,releases=0;
    ReceiveBudget(ReceiveAllocator& a,size_t cap):allocator_(a),cap_(cap<=hard_cap?cap:0) {}
    ReceiveBudget(const ReceiveBudget&)=delete;
    ReceiveBudget& operator=(const ReceiveBudget&)=delete;
    void* acquire(size_t n) noexcept {
        if(n==0 || n>cap_-live) return nullptr;
        void* p=allocator_.allocate(n); if(!p) return nullptr;
        live+=n; if(live>peak) peak=live; ++allocations; return p;
    }
    void release(void* p,size_t n) noexcept {if(!p)return;allocator_.release(p,n);live-=n;++releases;}
};
class ReceiveBlock {
    ReceiveBudget* budget_=nullptr; uint8_t* pointer_=nullptr; size_t size_=0;
public:
    ~ReceiveBlock(){reset();}
    ReceiveBlock()=default; ReceiveBlock(const ReceiveBlock&)=delete; ReceiveBlock& operator=(const ReceiveBlock&)=delete;
    bool acquire(ReceiveBudget* budget,size_t n) {
        if(!budget || pointer_) return false;
        auto* p=static_cast<uint8_t*>(budget->acquire(n)); if(!p) return false;
        pointer_=p; size_=n; budget_=budget; return true;
    }
    void reset(){if(pointer_)budget_->release(pointer_,size_);pointer_=nullptr;size_=0;budget_=nullptr;}
    uint8_t* data(){return pointer_;}
};
// Same outer framing semantics as Framer<4096>, with explicit temporary large leases.
class BudgetedFramer {
    std::array<uint8_t,4096> small_{};
    ReceiveBlock large_; ReceiveBudget* budget_; size_t cap_;
    uint32_t length_=0; size_t used_=0; unsigned prefix_=0; bool reading_=false, failed_=false, budget_failed_=false;
    bool fail(){failed_=true;large_.reset();return false;}
public:
    size_t peak=0; uint64_t bytes=0;
    BudgetedFramer(ReceiveBudget* budget,size_t cap):budget_(budget),cap_(cap) {}
    bool budget_failed() const{return budget_failed_;}
    void abort(){fail();}
    bool finish() const{return !failed_ && prefix_==0 && used_==0;}
    template<class Sink> bool feed(const uint8_t* p,size_t n,Sink sink) {
        if(failed_) return false;
        for(size_t i=0;i<n;++i) {
            ++bytes;
            if(!reading_) {
                const auto b=p[i]; length_|=uint32_t(b&127)<<(7*prefix_++);
                if(prefix_>3 || (prefix_==3 && (b&128))) return fail();
                if(b&128) continue;
                if(!length_ || length_>cap_) return fail();
                if(length_>small_.size() && !large_.acquire(budget_,length_)){budget_failed_=true;return fail();}
                reading_=true;
            } else {
                auto* body=length_>small_.size()?large_.data():small_.data(); const auto span=std::min<size_t>(n-i,length_-used_);
                std::memcpy(body+used_,p+i,span);
                used_+=span; bytes+=span-1; i+=span-1;
                if(used_>peak)peak=used_;
                if(used_==length_) {
                    if(!sink(body,used_)) return fail();
                    large_.reset(); length_=0;used_=0;prefix_=0;reading_=false;
                }
            }
        }
        return true;
    }
};
}
