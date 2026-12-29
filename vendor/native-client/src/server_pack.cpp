#include "server_pack.hpp"
#include "frame_resolution.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>
#include <unistd.h>
#include <vector>
#include <zlib.h>
#ifdef ESP_PLATFORM
#include "mbedtls/sha1.h"
#elif __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/evp.h>
#include <openssl/sha.h>
#endif
namespace mc {
bool hash_bytes(const uint8_t* p, size_t n, Sha1& out) {
#ifdef ESP_PLATFORM
    return mbedtls_sha1(p, n, out.data()) == 0;
#elif __APPLE__
    return n <= UINT32_MAX && CC_SHA1(p, CC_LONG(n), out.data());
#else
    return SHA1(p, n, out.data());
#endif
}
bool parse_sha1(std::string_view text, Sha1& out) {
    if (text.size() != 40) return false;
    Sha1 hex{};
    for (size_t i = 0; i < 40; ++i) {
        unsigned c = uint8_t(text[i]);
        unsigned h = c - '0' < 10 ? c - '0' : ((c | 32u) - 'a' < 6 ? (c | 32u) - 'a' + 10 : 16);
        if (h > 15) return false;
        hex[i / 2] = uint8_t((hex[i / 2] << 4) | h);
    }
    out = hex;
    return true;
}
std::string ServerPack::hex(const Sha1& digest) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string result(40, '0');
    for (size_t i = 0; i < digest.size(); ++i) {
        result[2 * i] = digits[digest[i] >> 4];
        result[2 * i + 1] = digits[digest[i] & 15];
    }
    return result;
}
std::string ServerPack::digest_hex() const {
    return zip_.data ? hex(digest_) : std::string{};
}
namespace {
bool map_readonly(Buffer& out, int fd, size_t offset, size_t size) {
    void* p = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, off_t(offset));
    if (p == MAP_FAILED) return false;
    out.data = static_cast<uint8_t*>(p);
    out.size = size;
    out.mapped = true;
    return true;
}
// Unmap each window immediately. A single SHA1(mapping, size) faults the entire
// archive into the client's RSS even though the mapping itself is read-only.
const char* file_digest(int fd, size_t size, Sha1& digest, const std::atomic<bool>& cancelled) {
#if defined(ESP_PLATFORM)
    struct Context {
        mbedtls_sha1_context ctx;
        Context() { mbedtls_sha1_init(&ctx); }
        ~Context() { mbedtls_sha1_free(&ctx); }
    } state;
    if (mbedtls_sha1_starts(&state.ctx)) return "pack-hash";
#elif defined(__APPLE__)
    CC_SHA1_CTX ctx;
    if (!CC_SHA1_Init(&ctx)) return "pack-hash";
#else
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha1(), nullptr) != 1) return "pack-hash";
#endif
    constexpr size_t window = 1024 * 1024;
    for (size_t pos = 0; pos < size; pos += window) {
        if (cancelled) return "cancelled";
        Buffer block;
        if (!map_readonly(block, fd, pos, std::min(window, size - pos))) return "pack-mmap";
#if defined(ESP_PLATFORM)
        if (mbedtls_sha1_update(&state.ctx, block.data, block.size)) return "pack-hash";
#elif defined(__APPLE__)
        if (!CC_SHA1_Update(&ctx, block.data, CC_LONG(block.size))) return "pack-hash";
#else
        if (EVP_DigestUpdate(ctx.get(), block.data, block.size) != 1) return "pack-hash";
#endif
    }
#if defined(ESP_PLATFORM)
    if (mbedtls_sha1_finish(&state.ctx, digest.data())) return "pack-hash";
#elif defined(__APPLE__)
    if (!CC_SHA1_Final(digest.data(), &ctx)) return "pack-hash";
#else
    if (EVP_DigestFinal_ex(ctx.get(), digest.data(), nullptr) != 1) return "pack-hash";
#endif
    return nullptr;
}
// Use bounded reads for scattered local records and stored CRCs. Only the
// central directory and the few assets actually used need to stay mapped in.
bool read_at(int fd, const uint8_t* bytes, size_t pos, uint8_t* dst, size_t count) {
    if (fd < 0) {
        std::memcpy(dst, bytes + pos, count);
        return true;
    }
    while (count) {
        const auto n = pread(fd, dst, count, off_t(pos));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        count -= size_t(n);
        pos += size_t(n);
        dst += n;
    }
    return true;
}
bool safe_path(std::string_view name) {
    if (name.empty() || name.front() == '/' || name.find_first_of("\\:") != name.npos) return false;
    for (unsigned char c : name)
        if (c < 32 || c == 127) return false;
    while (!name.empty()) {
        const auto slash = name.find('/');
        const auto part = name.substr(0, slash);
        if (part.empty() || part == "." || part == "..") return false;
        if (slash == name.npos) break;
        name.remove_prefix(slash + 1);
    }
    return true;
}
uint32_t le16(const uint8_t* p) {
    return p[0] | (uint32_t(p[1]) << 8);
}
uint32_t le32(const uint8_t* p) {
    return le16(p) | (le16(p + 2) << 16);
}
uint32_t be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
bool unpack(const uint8_t* in, size_t n, uint8_t* out, size_t len, int window) {
    z_stream s{};
    if (inflateInit2(&s, window) != Z_OK) return false;
    s.next_in = const_cast<Bytef*>(in);
    s.avail_in = uInt(n);
    s.next_out = out;
    s.avail_out = uInt(len);
    int result = inflate(&s, Z_FINISH);
    bool success = result == Z_STREAM_END && s.avail_in == 0 && s.total_out == len;
    inflateEnd(&s);
    return success;
}
// Indexed, noninterlaced 8-bit PNG. Other image types are optional and fall
// back to the client's own HUD. Decode to 182x5 RGBA once, outside rendering.
bool bar_sprite(const Buffer& png, Buffer& rgba) {
    const auto* p = png.data;
    if (png.size < 45 || std::memcmp(p, "\211PNG\r\n\032\n", 8)) return false;
    Buffer image, compressed;
    if (!image.alloc(183 * 5) || !compressed.alloc(png.size)) return false;
    uint8_t palette[256][4]{};
    for (auto& c : palette)
        c[3] = 255;
    size_t used = 0, colors = 0;
    bool header = false, end = false;
    for (size_t off = 8; png.size - off >= 12;) {
        const auto len = be32(p + off);
        if (len > png.size - off - 12) return false;
        const auto* chunk = p + off + 4;
        const auto* data = chunk + 4;
        if (crc32(0, chunk, len + 4) != be32(data + len)) return false;
        switch (be32(chunk)) {
        case 0x49484452:
            if (header || off != 8 || len != 13 || be32(data) != 182 || be32(data + 4) != 5 ||
                data[8] != 8 || data[9] != 3 || data[10] || data[11] || data[12])
                return false;
            header = true;
            break;
        case 0x504c5445:
            if (!len || len > 768 || len % 3) return false;
            colors = len / 3;
            for (size_t i = 0; i < colors; ++i)
                std::memcpy(palette[i], data + i * 3, 3);
            break;
        case 0x74524e53:
            if (len > colors) return false;
            for (unsigned i = 0; i < len; ++i)
                palette[i][3] = data[i];
            break;
        case 0x49444154:
            std::memcpy(compressed.data + used, data, len);
            used += len;
            break;
        case 0x49454e44:
            end = true;
            break;
        }
        off += len + 12;
        if (end) break;
    }
    if (!header || !end || !colors || !unpack(compressed.data, used, image.data, image.size, 15))
        return false;
    Buffer result;
    if (!result.alloc(182 * 5 * 4)) return false;
    for (int y = 0; y < 5; ++y) {
        uint8_t* row = image.data + y * 183 + 1;
        if (row[-1] > 4) return false;
        for (int x = 0; x < 182; ++x) {
            const int a = x ? row[x - 1] : 0, b = y ? row[x - 183] : 0, c = (x && y) ? row[x - 184] : 0;
            const int pa = std::abs(b - c), pb = std::abs(a - c), pc = std::abs(a + b - 2 * c);
            const int filter[] = {0, a, b, (a + b) / 2, pa <= pb && pa <= pc ? a : pb <= pc ? b : c};
            row[x] = uint8_t(row[x] + filter[row[-1]]);
            if (row[x] >= colors) return false;
            std::memcpy(result.data + (y * 182 + x) * 4, palette[row[x]], 4);
        }
    }
    rgba = std::move(result);
    return true;
}
} // namespace

void ServerPack::clear() {
    zip_.reset();
    bar_[0].reset();
    bar_[1].reset();
    entries_ = 0;
    directory_ = 0;
    digest_ = {};
    error_ = "";
}
bool ServerPack::mount(Buffer&& bytes, const Sha1& expected) {
    clear();
    if (!bytes.data || bytes.size > max_archive || bytes.size < 22) return fail("pack-size");
    Sha1 actual{};
    if (!hash_bytes(bytes.data, bytes.size, actual) || expected != actual) return fail("pack-sha1");
    return mount_verified(std::move(bytes), actual, -1, nullptr);
}
bool ServerPack::mount_file(int fd, size_t size, const Sha1& expected, const std::atomic<bool>& cancelled) {
    clear();
    if (size > max_archive || size < 22) return fail("pack-size");
    Sha1 actual{};
    if (auto err = file_digest(fd, size, actual, cancelled)) return fail(err);
    if (actual != expected) return fail("pack-sha1");
    Buffer bytes;
    if (!map_readonly(bytes, fd, 0, size)) return fail("pack-mmap");
    return mount_verified(std::move(bytes), actual, fd, &cancelled);
}
bool ServerPack::mount_verified(Buffer&& bytes, const Sha1& digest, int fd, const std::atomic<bool>* cancelled) {
    const size_t n = bytes.size;
    const auto* p = bytes.data;
    size_t e = n - 22;
    for (;; --e) {
        if (le32(p + e) == 0x06054b50 && le16(p + e + 20) == n - e - 22) break;
        if (!e || n - e >= 65557) return fail("pack-eocd");
    }
    directory_ = le32(p + e + 16);
    entries_ = uint16_t(le16(p + e + 10));
    if (le32(p + e + 4) || !entries_ || entries_ > 40000 || le16(p + e + 8) != entries_ ||
        directory_ > e || le32(p + e + 12) != e - directory_ || e - directory_ > 16 * 1024 * 1024)
        return fail("pack-directory");
    struct Record {
        size_t start, end, payload;
        uint32_t compressed, crc;
        bool stored;
    };
    std::vector<Record> records;
    std::vector<std::string_view> names;
    records.reserve(entries_);
    names.reserve(entries_);
    uint8_t scratch[65536];
    size_t off = directory_;
    unsigned metadata_count = 0;
    for (unsigned i = 0; i < entries_; ++i) {
        if (cancelled && *cancelled) return fail("cancelled");
        if (e - off < 46 || le32(p + off) != 0x02014b50) return fail("pack-central");
        const auto* c = p + off;
        const size_t name = le16(c + 28), span = 46 + name + le16(c + 30) + le16(c + 32);
        const auto flags = le16(c + 8), method = le16(c + 10);
        const auto crc = le32(c + 16), compressed = le32(c + 20), plain = le32(c + 24);
        // ZIP32, stored or raw deflate. Permit UTF-8, deflate level bits and data descriptors.
        if (span > e - off || !name || name > 1024 || le16(c + 34) || (flags & ~0x080eu) ||
            (method != 0 && method != 8) || (!method && compressed != plain) ||
            (method == 8 && !compressed) || (!plain && crc) || plain == UINT32_MAX)
            return fail("pack-record");
        std::string_view path(reinterpret_cast<const char*>(c + 46), name);
        if (!safe_path(path)) return fail("pack-path");
        names.push_back(path);
        const size_t local = le32(c + 42);
        if (local > directory_ || directory_ - local < 30 + name ||
            !read_at(fd, p, local, scratch, 30 + name) || le32(scratch) != 0x04034b50 ||
            le16(scratch + 6) != flags || le16(scratch + 8) != method ||
            le16(scratch + 26) != name || std::memcmp(scratch + 30, c + 46, name))
            return fail("pack-local");
        const size_t skip = 30 + name + le16(scratch + 28);
        if (skip > directory_ - local || compressed > directory_ - local - skip)
            return fail("pack-span");
        const size_t data = local + skip;
        size_t end = data + compressed;
        for (size_t k = 0; k < 12; k += 4) {
            const auto value = le32(scratch + 14 + k);
            if ((!(flags & 8) || value) && value != le32(c + 16 + k)) return fail("pack-local");
        }
        if (flags & 8) {
            const size_t available = std::min<size_t>(directory_ - end, 16);
            if (available < 12 || !read_at(fd, p, end, scratch, available)) return fail("pack-descriptor");
            if (available == 16 && le32(scratch) == 0x08074b50 && !std::memcmp(scratch + 4, c + 16, 12))
                end += 16;
            else if (!std::memcmp(scratch, c + 16, 12))
                end += 12;
            else
                return fail("pack-descriptor");
        }
        records.push_back({local, end, data, compressed, crc, method == 0});
        if (path == "pack.mcmeta") ++metadata_count;
        off += span;
    }
    if (off != e || metadata_count != 1) return fail("pack-manifest");
    std::sort(names.begin(), names.end());
    if (std::adjacent_find(names.begin(), names.end()) != names.end()) return fail("pack-duplicate");
    std::sort(records.begin(), records.end(), [](const auto& a, const auto& b) { return a.start < b.start; });
    size_t previous = 0;
    for (const auto& r : records) {
        if (r.start < previous) return fail("pack-overlap");
        previous = r.end;
        // Never inflate arbitrary entries. Deflated assets are CRC checked by read() on demand.
        if (!r.stored) continue;
        uLong crc = 0;
        for (size_t pos = 0; pos < r.compressed;) {
            if (cancelled && *cancelled) return fail("cancelled");
            const size_t len = std::min(sizeof(scratch), r.compressed - pos);
            if (!read_at(fd, p, r.payload + pos, scratch, len)) return fail("pack-read");
            crc = crc32(crc, scratch, uInt(len));
            pos += len;
        }
        if (crc != r.crc) return fail("pack-crc");
    }
    digest_ = digest;
    zip_ = std::move(bytes);
    Buffer meta;
    if (!read("pack.mcmeta", meta, 65536)) return fail("pack-metadata");
    std::string_view json(reinterpret_cast<char*>(meta.data), meta.size);
    if (json.find("\"pack\"") == json.npos ||
        (json.find("\"pack_format\"") == json.npos && json.find("\"min_format\"") == json.npos))
        return fail("pack-format");
    const char* paths[] = {"assets/minecraft/textures/gui/sprites/boss_bar/white_background.png",
                           "assets/minecraft/textures/gui/sprites/boss_bar/white_progress.png"};
    for (int i = 0; i < 2; ++i) {
        Buffer png;
        if (read(paths[i], png, 65536)) bar_sprite(png, bar_[i]);
    }
    return true;
}
bool ServerPack::read(std::string_view path, Buffer& out, size_t cap) const {
    out.reset();
    if (!zip_.data || path.empty() || path.front() == '/' || path.find("..") != path.npos ||
        path.find('\\') != path.npos)
        return false;
    // Directory bounds, offsets and spans were validated at mount.
    const auto* c = zip_.data + directory_;
    for (unsigned i = 0; i < entries_; ++i) {
        const size_t n = le16(c + 28);
        if (n == path.size() && !std::memcmp(c + 46, path.data(), n)) {
            const auto* local = zip_.data + le32(c + 42);
            const size_t len = le32(c + 24), z = le32(c + 20), method = le16(c + 10);
            // Bound the mapped input as well as the decoded output, even for
            // pathological streams containing many empty deflate blocks.
            const auto limit = std::min<size_t>(cap, 4 * 1024 * 1024);
            if (!len || len > limit || z > limit + 65536 || method != le16(local + 8) ||
                le16(local + 6) & 1 || !out.alloc(len))
                return false;
            const auto* data = local + 30 + le16(local + 26) + le16(local + 28);
            bool ok = false;
            if (!method && len == z) {
                std::memcpy(out.data, data, z);
                ok = true;
            } else if (method == 8)
                ok = unpack(data, z, out.data, len, -15);
            if (ok && crc32(0, out.data, uInt(len)) == le32(c + 16)) return true;
            out.reset();
            return false;
        }
        c += 46 + n + le16(c + 30) + le16(c + 32);
    }
    return false;
}
void ServerPack::draw_bar(uint16_t* dst, float progress, int color) const {
    constexpr uint16_t colors[] = {0xfab9, 0x557e, 0xf226, 0x5666, 0xff24, 0xaa7b, 0xffff};
    for (int y = 0; y < 5; ++y)
        for (int x = 0; x < 122; ++x) {
            const bool filled = x < 122 * progress;
            auto& pixel = dst[(y+3)*ASTRA_FRAME_WIDTH+x+(ASTRA_FRAME_WIDTH-122)/2];
            if (color == 6 && bar_[filled].data) {
                const auto* p = bar_[filled].data + 4 * (y * 182 + x * 182 / 122);
                if (p[3] >= 128) pixel = uint16_t((p[0] >> 3) << 11 | (p[1] >> 2) << 5 | (p[2] >> 3));
            } else
                pixel = (y == 0 || y == 4 || x == 0 || x == 121) ? 0x0841
                        : filled                                 ? colors[std::clamp(color, 0, 6)]
                                                                 : 0x3186;
        }
}
} // namespace mc
