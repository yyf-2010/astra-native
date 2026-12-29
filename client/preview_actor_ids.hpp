#pragma once

#include "block_actors.hpp"
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace astra {
// Preview-only resource. Do not open files from the network callback.
// Call load(preview_directory_fd) once per cache, release() after rendering
// stops. Readers require the mapping to remain live and immutable. Entity
// and state results are signed: -1 is a miss, 0 is a real registry value.
class PreviewActorIds {
  public:
    enum class Error { none, open, metadata, mapping, header, checksum, records, registry };

    PreviewActorIds() = default;
    PreviewActorIds(const PreviewActorIds&) = delete;
    PreviewActorIds& operator=(const PreviewActorIds&) = delete;
    ~PreviewActorIds() { release(); }

    unsigned load(int root) noexcept {
        release();
        error_ = Error::none;
        const int fd = ::openat(root, "actors.aid", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return fail(Error::open);
        struct stat st{};
        if (::fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid() ||
            st.st_nlink != 1 || !(st.st_mode & 0400) || (st.st_mode & 07177) ||
            st.st_size != off_t(file_size)) {
            ::close(fd);
            return fail(Error::metadata);
        }
        mapping_ = ::mmap(nullptr, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
        ::close(fd);
        if (mapping_ == MAP_FAILED) return fail(Error::mapping);
        const auto* data = static_cast<const uint8_t*>(mapping_);
        Header h;
        std::memcpy(&h, data, sizeof(h));
        if (std::memcmp(h.magic, "AAI1", 4) || h.protocol != 774 || h.stride != stride ||
            h.entities != entity_count || h.states != state_count || h.bytes != payload)
            return fail(Error::header);
        const auto crc = crc32(0, data, offsetof(Header, crc));
        if (crc32(crc, data + sizeof(h), payload) != h.crc) return fail(Error::checksum);
        const auto* first = data + sizeof(h);
        const auto* second = first + entity_count*stride;
        if (!valid(first, entity_count, true) || !valid(second, state_count, false))
            return fail(Error::records);
        entities_ = first;
        states_ = second;
        using mc::live::block_actor_hash;
        if (entity(block_actor_hash("minecraft:acacia_boat")) != 0 ||
            entity(block_actor_hash("minecraft:zombie")) != 150 ||
            state(block_actor_hash("minecraft:air")) != 0 ||
            state(block_actor_hash("minecraft:stone")) != 1 ||
            state(block_actor_hash("minecraft:oak_log[axis=y]")) != 137 ||
            state(block_actor_hash("minecraft:oak_stairs")) != 3717)
            return fail(Error::registry);
        return entity_count + state_count;
    }

    void release() noexcept {
        entities_ = states_ = nullptr;
        if (mapping_ != MAP_FAILED) ::munmap(mapping_, file_size);
        mapping_ = MAP_FAILED;
    }
    Error error() const noexcept { return error_; }
    int entity(uint64_t key) const noexcept { return lookup(entities_, entity_count, key); }
    int state(uint64_t key) const noexcept { return lookup(states_, state_count, key); }

  private:
    struct Header {
        char magic[4];
        uint16_t protocol, stride;
        uint32_t entities, states, bytes, crc;
    };
    static_assert(sizeof(Header) == 24 && offsetof(Header, crc) == 20);
    static_assert(std::endian::native == std::endian::little);
    static constexpr unsigned stride = 10; // packed <QH>, unaligned
    static constexpr unsigned entity_count = 156; // no player
    static constexpr unsigned state_count = 29671 + 777; // exact states + bare defaults
    static constexpr unsigned payload = (entity_count + state_count)*stride;
    static constexpr size_t file_size = sizeof(Header) + payload;

    void* mapping_ = MAP_FAILED;
    const uint8_t* entities_ = nullptr;
    const uint8_t* states_ = nullptr;
    Error error_ = Error::none;

    unsigned fail(Error error) noexcept {
        release();
        error_ = error;
        return 0;
    }
    template<typename T>
    static T read(const uint8_t* p) noexcept {
        T value;
        std::memcpy(&value, p, sizeof(value));
        return value;
    }
    static bool valid(const uint8_t* rows, unsigned n, bool entities) noexcept {
        uint64_t previous = 0;
        bool seen[157]{};
        for (unsigned i = 0; i < n; ++i) {
            const auto* p = rows + i*stride;
            const auto key = read<uint64_t>(p);
            const auto value = read<uint16_t>(p + 8);
            if (key <= previous) return false;
            if (entities) {
                if (value > 156 || value == 155 || seen[value]) return false;
                seen[value] = true;
            } else if (value > 29670) return false;
            previous = key;
        }
        return true;
    }
    static int lookup(const uint8_t* rows, unsigned n, uint64_t key) noexcept {
        if (!rows || !key) return -1;
        unsigned lo = 0, hi = n;
        while (lo < hi) {
            const unsigned mid = lo + (hi-lo)/2;
            const auto* p = rows + mid*stride;
            const auto current = read<uint64_t>(p);
            if (current == key) return read<uint16_t>(p + 8);
            if (current < key) lo = mid+1;
            else hi = mid;
        }
        return -1;
    }
};
} // namespace astra
