#pragma once
#include "pack_transfer.hpp"
#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <vector>

namespace mc::live {
// 774 resource-pack push/pop is a stack by UUID, not by URL. A failed
// optional replacement must not erase a previously verified texture set.
// Only the I/O thread changes this queue. The downloader gets a stable
// address even if more offers arrive during a transfer.
class PackLayers {
  public:
    using Id = std::array<uint8_t,16>;
    static constexpr size_t limit=8;
    struct Offer {
        Id id{};
        bool required=false;
        std::unique_ptr<PackTransfer> transfer;
    };
    enum class Admission { accepted, unsupported, full };
    Admission push(const Id& id, bool required, std::string_view url, std::string_view hash,
                   const TcpEndpoint& origin) {
        auto transfer=std::make_unique<PackTransfer>(origin);
        if (!transfer->prepare(url,hash)) return Admission::unsupported;
        const auto same=[&](const auto& entry){return entry.id==id;};
        // Reserve capacity for outstanding distinct IDs as well as mounts.
        std::vector<Id> ids;
        auto add=[&](const Id& key) {
            if (std::find(ids.begin(),ids.end(),key)==ids.end()) ids.push_back(key);
        };
        for (const auto& layer:layers_) add(layer.id);
        for (const auto& offer:queue_) add(offer.id);
        if (current_.transfer && !discarded_) add(current_.id);
        add(id);
        if (ids.size()>limit) return Admission::full;
        std::erase_if(queue_,same);
        if (current_.transfer && current_.id==id) cancel();
        queue_.push_back({id,required,std::move(transfer)});
        return Admission::accepted;
    }
    bool next() {
        if (current_.transfer || queue_.empty()) return false;
        current_=std::move(queue_.front());
        queue_.erase(queue_.begin());
        discarded_=false;
        return true;
    }
    const Offer& current() const { return current_; }
    bool discarded() const { return discarded_; }
    void cancel() {
        if (current_.transfer) {
            discarded_=true;
            current_.transfer->cancel();
        }
    }
    // Call only after joining the worker or on a verified memory cache hit.
    bool finish(bool verified) {
        if (!current_.transfer) return false;
        const bool commit=!discarded_ && verified;
        if (commit) {
            std::erase_if(layers_,[&](const auto& layer){return layer.id==current_.id;});
            layers_.push_back({current_.id,current_.transfer->digest_hex()});
        }
        current_.transfer->reset();
        current_={};
        return commit;
    }
    bool pop(const Id* id) {
        const auto same=[&](const auto& entry){return !id || entry.id==*id;};
        std::erase_if(queue_,same);
        if (current_.transfer && same(current_)) cancel();
        return std::erase_if(layers_,same)!=0;
    }
    std::string digests() const {
        std::string result;
        for (const auto& layer:layers_) {
            if (!result.empty()) result+=' ';
            result+=layer.hash;
        }
        return result;
    }
    bool top_is(std::string_view hash) const { return !layers_.empty() && layers_.back().hash==hash; }
  private:
    struct Layer { Id id; std::string hash; };
    std::vector<Layer> layers_;
    std::vector<Offer> queue_;
    Offer current_;
    bool discarded_=false;
};
} // namespace mc::live
