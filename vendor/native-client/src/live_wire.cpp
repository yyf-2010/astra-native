#include "live_wire.hpp"
#include "local_registry_bounds.hpp"
#ifdef ESP_PLATFORM
#include "esp_rom_md5.h"
#elif __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/evp.h>
#endif
namespace mc::live {
bool valid_nick(std::string_view name) {
    if (name.empty() || name.size() > 16) return false;
    for (char c : name)
        if (!(('A' <= c && c <= 'Z') || ('a' <= c && c <= 'z') || ('0' <= c && c <= '9') || c == '_'))
            return false;
    return true;
}
// Protocol's name-based UUID for an offline-mode server; never an account token.
void offline_uuid(std::string_view name, uint8_t out[16]) {
    char prefix[32] = "OfflinePlayer:";
    const size_t len = std::min<size_t>(name.size(), 16);
    if (len) std::memcpy(prefix + 14, name.data(), len);
#ifdef ESP_PLATFORM
    md5_context_t ctx{};
    esp_rom_md5_init(&ctx);
    esp_rom_md5_update(&ctx, prefix, 14 + len);
    esp_rom_md5_final(out, &ctx);
#elif __APPLE__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CC_MD5(prefix, CC_LONG(14 + len), out);
#pragma clang diagnostic pop
#else
    EVP_Digest(prefix, 14 + len, out, nullptr, EVP_md5(), nullptr);
#endif
    out[6] = (out[6] & 15) | 0x30;
    out[8] = (out[8] & 63) | 0x80;
}
bool Registry::read_dimension(In& r, Dimension& d) {
    uint8_t type;
    if (!r.byte(type) || type != 10) return false;
    bool lo = false, h = false;
    while (r.byte(type)) {
        if (!type)
            return lo && h && d.min_y >= -2032 && d.min_y < 2032 && d.height >= 16 &&
                   d.height <= 2032 - d.min_y && d.min_y % 16 == 0 && d.height % 16 == 0;
        std::string_view key;
        if (!r.tag_string(key)) return false;
        if (key == "min_y") {
            if (lo || type != 3 || !r.fixed(d.min_y)) return false;
            lo = true;
        } else if (key == "height") {
            if (h || type != 3 || !r.fixed(d.height)) return false;
            h = true;
        } else if (!r.payload(type))
            return false;
    }
    return false;
}
int Registry::lookup(std::string_view name) const {
    for (size_t j = 0; j < count; ++j)
        if (name == entries_[j].name) return entries_[j].size;
    size_t builtin = local_builtin_registry_count(name);
    return builtin ? int(builtin) : -1;
}
bool Registry::accept(const uint8_t* data, size_t size) {
    if (size > 524288 || size > 4194304 - bytes) return false;
    In in{data, size};
    int32_t id, n;
    if (!in.var(id)) return false;
    std::string_view name, tmp;
    if (id == 7) {
        if (count == 96 || !in.string(name, 127) || name.empty() || name.find('\0') != name.npos ||
            !in.count(n, 4096) || lookup(name) != -1)
            return false;
        bool dim = name == "minecraft:dimension_type";
        if (dim && n > 64) return false;
        auto staged=variants_;
        for (int i = 0; i < n; ++i) {
            bool present;
            if (!in.string(tmp, 256) || tmp.empty() || !in.flag(present) || !present) return false;
            if (dim) {
                if (!read_dimension(in, dimensions_[i])) return false;
            } else if (!in.nbt())
                return false;
            staged.add(name,i,tmp);
        }
        if (in.n) return false;
        if (dim) dimension_count_ = n;
        variants_=staged;
        auto& e = entries_[count++];
        std::memcpy(e.name, name.data(), name.size());
        e.size = n;
    } else if (id == 13 || id == 0x84) {
        if (!in.count(n, 128)) return false;
        size_t ids = 0;
        for (int j = 0; j < n; ++j) {
            int32_t groups;
            if (!in.string(name, 256) || !in.count(groups, 8192)) return false;
            int limit = lookup(name);
            if (limit < 0 && groups) return false;
            for (int i = 0; i < groups; ++i) {
                int32_t elements;
                if (!in.string(tmp, 256) || tmp.empty() || !in.count(elements, 65536)) return false;
                ids += elements;
                if (ids > 131072) return false;
                while (elements--) {
                    int32_t v;
                    if (!in.count(v, limit - 1)) return false;
                }
            }
        }
        if (in.n) return false;
        tags = ids;
    } else
        return false;
    bytes += size;
    return true;
}
} // namespace mc::live
