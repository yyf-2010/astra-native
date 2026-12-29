#pragma once
#include "native_memory.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace mc {
using Sha1 = std::array<uint8_t, 20>;
bool parse_sha1(std::string_view text, Sha1& out);
bool hash_bytes(const uint8_t* p, size_t n, Sha1& out);

// The archive may use an immutable file mapping. No extract-to-disk, script, shader or native-code path.
// Load the server's actual GUI resources, preserve a read-only ZIP for lazy lookups.
class ServerPack {
  public:
    static constexpr size_t max_archive = 128 * 1024 * 1024;
    bool mount(Buffer&& bytes, const Sha1& expected);
    // Empty until a verified archive is mounted.
    std::string digest_hex() const;
    bool matches(const Sha1& expected) const { return zip_.data && digest_ == expected; }
    bool read(std::string_view path, Buffer& out, size_t max_bytes) const;
    size_t bytes() const { return zip_.size; }
    size_t entries() const { return entries_; }
    size_t gui_count() const {
        return unsigned(bar_[0].data != nullptr) + unsigned(bar_[1].data != nullptr);
    }
    const char* error() const { return error_; }
    void draw_bar(uint16_t* dst, float progress, int color) const;
    void clear();

  private:
    friend class PackTransfer;
    static std::string hex(const Sha1& digest);
    bool mount_file(int fd, size_t size, const Sha1& expected, const std::atomic<bool>& cancelled);
    bool mount_verified(Buffer&& bytes, const Sha1& digest, int fd, const std::atomic<bool>* cancelled);
    Buffer zip_, bar_[2];
    Sha1 digest_{};
    uint32_t directory_ = 0;
    uint16_t entries_ = 0;
    const char* error_ = "";
    bool fail(const char* why) {
        clear();
        error_ = why;
        return false;
    }
};
} // namespace mc
