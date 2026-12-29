// Link with astra_protocol. No sockets or real DNS. Pass --large for the disk/RSS checks.
#include "pack_transfer.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string_view>
#include <sys/resource.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <zlib.h>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "pack_transfer.cpp:%d: %s\n", __LINE__, #expr); std::abort(); \
} } while (false)

namespace mc {
// The only test entry. The production class has no public resolver or alternate URL API.
struct PackTransferTest {
    static inline thread_local uint32_t ip = 0x5db8d822;
    static inline thread_local unsigned lookups = 0;
    static bool resolve(const char* host, uint32_t& result) {
        CHECK(std::string_view(host)=="packs.example.invalid");
        ++lookups;
        result = ip;
        return ip != 0xffffffffu;
    }
    static void run(PackTransfer& transfer, ServerPack& output, TcpSystem& tcp, const IoClock& clock) {
        lookups = 0;
        transfer.run_with(output, {tcp, clock, resolve});
    }
};
} // namespace mc

namespace {
namespace fs = std::filesystem;
using namespace mc;
using View = std::string_view;
using std::string;
const TcpEndpoint origin{"packs.example.invalid",8080};
constexpr char url[] = "http://packs.example.invalid:8080/synthetic?key=redacted-test";
constexpr char meta[] = R"({"pack":{"pack_format":75,"description":"synthetic"}})";
constexpr char asset[] = "assets/demo/textures/a.png";
constexpr size_t MiB = 1024 * 1024;

string digest(View bytes) {
    Sha1 hash{};
    CHECK(hash_bytes(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), hash));
    string result;
    for (auto byte : hash) {
        result += "0123456789abcdef"[byte >> 4];
        result += "0123456789abcdef"[byte & 15];
    }
    return result;
}
void u16(string& dst, uint32_t v) {
    dst.push_back(char(v));
    dst.push_back(char(v >> 8));
}
void u32(string& dst, uint32_t v) {
    u16(dst, v);
    u16(dst, v >> 16);
}
void put32(string& dst, size_t off, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) dst.at(off + i) = char(v >> (8 * i));
}
string deflated(View data) {
    z_stream z{};
    CHECK(deflateInit2(&z, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    string out(compressBound(data.size()), '\0');
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    z.avail_in = uInt(data.size());
    z.next_out = reinterpret_cast<Bytef*>(out.data());
    z.avail_out = uInt(out.size());
    CHECK(deflate(&z, Z_FINISH) == Z_STREAM_END);
    out.resize(z.total_out);
    CHECK(deflateEnd(&z) == Z_OK);
    return out;
}
struct Zip {
    string local, central;
    unsigned count = 0;
    size_t zeros = 0; // Optional virtual payload of the last stored entry.
    void add(View name, View plain, bool compress = false, int descriptor = 0, size_t pad = 0) {
        CHECK(!zeros && (!pad || (!compress && !descriptor && plain.empty())));
        string data = compress ? deflated(plain) : string(plain);
        auto crc = crc32(0, reinterpret_cast<const Bytef*>(plain.data()), uInt(plain.size()));
        if (pad) {
            zeros = pad;
            static const Bytef block[32768]{};
            for (size_t i = 0; i < pad; i += sizeof(block))
                crc = crc32(crc, block, uInt(std::min(sizeof(block), pad - i)));
        }
        string fields, sizes;
        u16(fields, 20);
        u16(fields, 0x800 | (descriptor ? 8 : 0));
        u16(fields, compress ? 8 : 0);
        u32(fields, 0);
        u32(sizes, uint32_t(crc));
        u32(sizes, uint32_t(data.size() + pad));
        u32(sizes, uint32_t(plain.size() + pad));
        u32(central, 0x02014b50);
        u16(central, 20);
        central += fields + sizes;
        u16(central, uint32_t(name.size()));
        central.append(12, '\0');
        u32(central, uint32_t(local.size()));
        central += name;
        u32(local, 0x04034b50);
        local += fields;
        local += descriptor ? string(12, '\0') : sizes;
        u16(local, uint32_t(name.size()));
        u16(local, 0);
        local += name;
        local += data;
        if (descriptor == 2) u32(local, 0x08074b50);
        if (descriptor) local += sizes;
        ++count;
    }
    string tail() const {
        string out = central;
        u32(out, 0x06054b50);
        u32(out, 0);
        u16(out, count);
        u16(out, count);
        u32(out, uint32_t(central.size()));
        u32(out, uint32_t(local.size() + zeros));
        u16(out, 0);
        return out;
    }
    string bytes() const {
        CHECK(!zeros);
        return local + tail();
    }
};
string sample(View content = "resource") {
    Zip zip;
    zip.add("pack.mcmeta", meta);
    zip.add(asset, content);
    return zip.bytes();
}
string fixed(View data) {
    return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(data.size()) + "\r\n\r\n" + string(data);
}
string hex_size(size_t n) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%zX", n);
    return buffer;
}
constexpr char chunk_header[] = "HTTP/1.1 200 OK\r\nTransfer-Encoding:\tChUnKeD \r\n\r\n";
string chunked(View bytes) {
    string wire = chunk_header;
    for (size_t part : {size_t(1), size_t(15), bytes.size() - 16}) {
        wire += hex_size(part) + ";foo=\"a;\\\"b\";bar=x;flag\r\n";
        wire += bytes.substr(0, part);
        bytes.remove_prefix(part);
        wire += "\r\n";
    }
    return wire + "0;last\r\nX-Test: ok\r\n\r\n";
}

struct Temp {
    fs::path dir;
    Temp() {
        auto base = fs::absolute(__FILE__).parent_path().parent_path() / "build" / "transfer28";
        fs::create_directories(base);
        auto name = (base / "cache-XXXXXX").string();
        CHECK(mkdtemp(name.data()));
        dir = name;
        use(dir);
    }
    static void use(const fs::path& path) { CHECK(setenv("ASTRA_PACK_DIR", path.c_str(), 1) == 0); }
    ~Temp() { fs::remove_all(dir); }
    fs::path file(View sha) const { return dir / (string(sha) + ".pack"); }
    size_t count() const {
        size_t n = 0;
        for (auto& entry : fs::directory_iterator(dir)) {
            CHECK(!entry.path().filename().string().starts_with(".pack-"));
            ++n;
        }
        return n;
    }
};
void write_file(const fs::path& file, View bytes, mode_t mode = 0600) {
    std::ofstream out(file, std::ios::binary);
    out.write(bytes.data(), std::streamsize(bytes.size()));
    out.close();
    CHECK(out && chmod(file.c_str(), mode) == 0);
}
string contents(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    CHECK(in);
    return string(std::istreambuf_iterator<char>(in), {});
}
struct stat info(const fs::path& path) {
    struct stat st{};
    CHECK(lstat(path.c_str(), &st) == 0);
    return st;
}

// Fragment replies arbitrarily, inject clean EOF/errors, and advance virtual time.
struct Wire final : TcpSystem, IoClock {
    std::vector<string> replies, requests;
    size_t piece = SIZE_MAX, split = 0, pos = 0, zeros = 0;
    string suffix;
    uint64_t now = 0, step = 0;
    unsigned opened = 0, closed = 0;
    uint16_t port = 8080;
    bool stall = false, broken = false, stall_connect = false, stall_send = false;
    PackTransfer* cancel = nullptr;
    std::function<void()> on_first_read;
    explicit Wire(string data = {}) : replies{std::move(data)} {}
    uint64_t now_ms() const override { return now; }
    SystemResult open(bool ipv6) override {
        CHECK(!ipv6 && opened < replies.size() && opened == closed);
        requests.emplace_back();
        ++opened;
        pos = 0;
        return {42, 0};
    }
    SystemResult connect(int, const TcpEndpoint& ep) override {
        CHECK(ep.address == "93.184.216.34" && ep.port == port);
        if (stall_connect) return {-1, EINPROGRESS};
        return {0, 0};
    }
    WaitResult wait(int, bool writing, int timeout) override {
        if (writing || (stall && pos >= replies[opened - 1].size())) {
            now += uint64_t(timeout);
            return {WaitCode::timeout};
        }
        return {WaitCode::ready};
    }
    int connect_error(int) override { return 0; }
    SystemResult receive(int, uint8_t* dst, size_t n) override {
        if (!pos && on_first_read) on_first_read();
        if (cancel && pos) cancel->cancel();
        now += step;
        n = std::min(n, piece);
        if (pos < split) n = std::min(n, split - pos);
        auto& data = replies[opened - 1];
        if (pos < data.size()) {
            n = std::min(n, data.size() - pos);
            std::memcpy(dst, data.data() + pos, n);
        } else if (pos < data.size() + zeros) {
            n = std::min(n, data.size() + zeros - pos);
            std::memset(dst, 0, n);
        } else {
            const auto off = pos - data.size() - zeros;
            if (off == suffix.size()) return broken ? SystemResult{-1, EIO} : SystemResult{0, 0};
            n = std::min(n, suffix.size() - off);
            std::memcpy(dst, suffix.data() + off, n);
        }
        pos += n;
        return {int64_t(n), 0};
    }
    SystemResult send(int, const uint8_t* ptr, size_t n) override {
        if (stall_send) return {-1, EAGAIN};
        n = std::min<size_t>(7, n);
        requests.back().append(reinterpret_cast<const char*>(ptr), n);
        return {int64_t(n), 0};
    }
    int close(int) noexcept override {
        ++closed;
        return 0;
    }
};
void run(PackTransfer& transfer, ServerPack& out, Wire& wire) {
    PackTransferTest::run(transfer, out, wire, wire);
    CHECK(wire.opened == wire.closed);
}
void expect_failure(Wire& wire, View sha, View error, bool cancel = false) {
    PackTransfer transfer(origin);
    ServerPack out;
    CHECK(transfer.prepare(url, sha));
    if (cancel) transfer.cancel();
    run(transfer, out, wire);
    CHECK(transfer.state() == PackTransfer::failed && out.digest_hex().empty());
    CHECK(transfer.digest_hex() == sha);
    View why = transfer.error();
    if (!error.empty() && why != error) {
        std::fprintf(stderr, "Expected %s, got %s\n", string(error).c_str(), transfer.error());
        CHECK(false);
    }
    CHECK(!why.empty() && why.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == why.npos);
}
void verify(Wire& wire, View sha, size_t len, bool cached = false, View address = url) {
    PackTransfer transfer({origin.address,wire.port});
    ServerPack out;
    CHECK(transfer.prepare(address, sha));
    run(transfer, out, wire);
    if (transfer.state() != PackTransfer::ready) std::fprintf(stderr, "Transfer: %s\n", transfer.error());
    CHECK(transfer.state() == PackTransfer::ready && !*transfer.error());
    CHECK(transfer.cached(out) && out.digest_hex() == sha && out.bytes() == len);
    CHECK(transfer.received() == (cached ? 0 : len));
    CHECK(transfer.expected() == (cached ? 0 : len));
    CHECK(PackTransferTest::lookups == (cached ? 0u : 1u));
    Buffer bytes;
    CHECK(out.read("pack.mcmeta", bytes, 65536));
    CHECK(View(reinterpret_cast<char*>(bytes.data), bytes.size) == meta);
    CHECK(!out.read("../pack.mcmeta", bytes, 65536) && !out.read(asset, bytes, 0));
    if (len < MiB) CHECK(out.read(asset, bytes, MiB));
    transfer.reset();
    CHECK(transfer.digest_hex().empty() && !transfer.cached(out));
    out.clear();
    CHECK(out.digest_hex().empty());
}

Zip large_zip(size_t length) {
    Zip zip;
    zip.add("pack.mcmeta", meta);
    const size_t overhead = zip.local.size() + zip.tail().size() + 30 + 46 + 2 * View(asset).size();
    zip.add(asset, "", false, 0, length - overhead);
    CHECK(zip.local.size() + zip.zeros + zip.tail().size() == length);
    return zip;
}

long peak_kib() {
    struct rusage stats{};
    CHECK(!getrusage(RUSAGE_SELF, &stats));
#ifdef __APPLE__
    return stats.ru_maxrss / 1024;
#else
    return stats.ru_maxrss;
#endif
}
void large() {
    static_assert(ServerPack::max_archive == 128 * MiB);
    Temp temp;
    const auto initial = peak_kib();
    for (size_t len : {13 * MiB, 128 * MiB}) {
        // Independent SHA-1 of the deterministic ZIP stream, with no full-size test buffer.
        const char* sha = len == 13 * MiB ? "6118b226f8e7c87962d313052936b385f58f015f"
                                         : "d39b6bf95403cb829c1497017697ed6ad10c1cc8";
        const auto zip = large_zip(len);
        Wire wire;
        if (len == 13 * MiB) {
            wire.replies[0] = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(len) + "\r\n\r\n" + zip.local;
            wire.suffix = zip.tail();
        } else {
            wire.replies[0] = chunk_header + hex_size(zip.local.size()) + "\r\n" + zip.local + "\r\n" +
                              hex_size(zip.zeros) + "\r\n";
            wire.suffix = "\r\n" + hex_size(zip.tail().size()) + "\r\n" + zip.tail() + "\r\n0\r\n\r\n";
        }
        wire.piece = 16381;
        wire.zeros = zip.zeros;
        verify(wire, sha, len);
        const auto file = temp.file(sha);
        CHECK(fs::file_size(file) == len && (info(file).st_mode & 0777) == 0400);
        const auto after = peak_kib();
        Wire repeat;
        verify(repeat, sha, len, true);
        std::printf("%zu MiB: initial=%ld KiB, transfer peak=%ld KiB, cache peak=%ld KiB\n",
                    len / MiB, initial, after, peak_kib());
    }
    Wire over("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n");
    over.zeros = ServerPack::max_archive + 1;
    expect_failure(over, digest("too large"), "download-size");
    CHECK(temp.count() == 2);
    std::printf("128 MiB + 1 close-delimited rejected, peak=%ld KiB\n", peak_kib());
#ifndef ASTRA_SANITIZE
    CHECK(peak_kib() - initial < 32 * 1024);
#endif
}

void preparation() {
    const auto bytes = sample(), sha = digest(bytes);
    PackTransfer transfer(origin);
    ServerPack out;
    CHECK(out.digest_hex().empty() && transfer.digest_hex().empty());
    for (auto invalid : {"", "abc", "0x00000000000000000000000000000000000000",
                         "000000000000000000000000000000000000000g",
                         "00000000000000000000000000000000000000000"})
        CHECK(!transfer.prepare(url, invalid) && transfer.digest_hex().empty());
    for (auto invalid : {"", "/relative", "https://packs.example.invalid/path", "http://example.invalid/",
                         "http://packs.example.invalid", "http://packs.example.invalid.evil.invalid/",
                         "http://packs.example.invalid@localhost/", "http://user@packs.example.invalid/",
                         "http://packs.example.invalid:443/x", "http://packs.example.invalid:8081/x",
                         "http://packs.example.invalid:8080//x", "http://packs.example.invalid:/x",
                         "http://packs.example.invalid/space test", "http://packs.example.invalid/x#anchor",
                         "http://packs.example.invalid/\\x", "http://packs.example.invalid/x\r\nHost: x"})
        CHECK(!transfer.prepare(invalid, sha) && transfer.digest_hex().empty());
    CHECK(!transfer.prepare(url + string(2048, 'a'), sha));
    string upper = sha;
    for (auto& c : upper) c = char(std::toupper(static_cast<unsigned char>(c)));
    CHECK(transfer.prepare(url, upper) && transfer.digest_hex() == sha);
    CHECK(!transfer.prepare(url, digest("other")) && transfer.digest_hex() == sha);
    Sha1 expected{};
    CHECK(parse_sha1(sha, expected));
    Buffer data;
    CHECK(data.alloc(bytes.size()));
    std::memcpy(data.data, bytes.data(), bytes.size());
    CHECK(out.mount(std::move(data), expected) && transfer.cached(out) && out.digest_hex() == sha);
    transfer.reset();
    CHECK(!transfer.prepare("http://packs.example.invalid/a", sha));
    PackTransfer standard({origin.address,80});
    CHECK(standard.prepare("http://packs.example.invalid/a", sha));
    standard.reset();
    CHECK(standard.prepare("http://packs.example.invalid:80/a", sha));
    standard.reset();
    PackTransfer disabled;
    CHECK(!disabled.prepare(url, sha));
    CHECK(!transfer.cached(out) && transfer.digest_hex().empty());
    CHECK(!out.mount(Buffer{}, expected) && out.digest_hex().empty());
}
void fragmentation() {
    Temp temp;
    const auto bytes = sample(), sha = digest(bytes);
    const string close = "HTTP/1.0 200 OK\r\nConnection: close\r\n\r\n" + bytes;
    size_t splits = 0, cuts = 0;
    for (const auto& wire : {fixed(bytes), chunked(bytes), close}) {
        for (size_t cut = 1; cut < wire.size(); ++cut) {
            Wire w(wire);
            w.split = cut;
            verify(w, sha, bytes.size());
            CHECK(fs::remove(temp.file(sha)));
            ++splits;
        }
        for (size_t cut = 0; cut < wire.size(); ++cut) {
            Wire w(wire.substr(0, cut));
            expect_failure(w, sha, "");
            CHECK(temp.count() == 0);
            ++cuts;
        }
        for (unsigned piece : {1, 2, 3, 7, 19, 31, 4096}) {
            Wire w(wire);
            w.piece = piece;
            verify(w, sha, bytes.size());
            CHECK(contents(temp.file(sha)) == bytes && fs::remove(temp.file(sha)));
        }
    }
    Wire interim("HTTP/1.1 103 Early Hints\r\nX-Ignore: a\r\n\r\nHTTP/1.1 200\r\n"
                 "ConTent-Length:\t" + std::to_string(bytes.size()) + " \t\r\nContent-Encoding: identity\r\n\r\n" + bytes);
    interim.piece = 1;
    verify(interim, sha, bytes.size());
    CHECK(fs::remove(temp.file(sha)));
    Wire partial("HTTP/1.1 200 OK\r\n\r\n" + bytes);
    partial.piece = 17;
    partial.step = 250; // A transport timeout with bytes must not discard the bytes.
    verify(partial, sha, bytes.size());
    CHECK(temp.count() == 1);
    std::printf("%zu distinct splits, %zu truncated responses, byte-by-byte reads passed\n", splits, cuts);
}
void bad_responses() {
    Temp temp;
    const auto bytes = sample(), sha = digest(bytes);
    const string ok = "HTTP/1.1 200 OK\r\n";
    auto reject = [&](const string& input, View error) {
        Wire w(input);
        expect_failure(w, sha, error);
        CHECK(temp.count() == 0);
    };
    for (auto status : {"20", "0200", "20x", "2OO", "2000", "200OK", "+200", " 200", "099", "600"})
        reject("HTTP/1.1 " + string(status) + " test\r\n\r\n" + bytes, "download-status");
    for (auto status : {"101", "204", "206", "304", "401", "403", "404", "429", "500", "503", "599"})
        reject("HTTP/1.1 " + string(status) + " redacted-test\r\nX-Secret: xxx\r\n\r\n" + bytes,
               "download-http-" + string(status));
    reject("HTTP/2 200 OK\r\n\r\n", "download-status");
    reject(ok + "X: " + string(17000, 'x') + "\r\n\r\n", "download-header-limit");
    reject(ok + "X: missing-end", "download-truncated-header");
    reject(ok + "X: value\n\n", "download-crlf");
    reject(ok + "X: a\rb\r\n\r\n", "download-control");
    reject(ok + " X: wrapped\r\n\r\n", "download-header");
    reject(ok + "Content-Length : 200\r\n\r\n", "download-header");
    reject(ok + "Content-Length: \r\n\r\n", "download-length");
    reject(ok + "Content-Length: +22\r\n\r\n", "download-length");
    reject(ok + "Content-Length: 22,22\r\n\r\n", "download-length");
    reject(ok + "Content-Length: 0\r\n\r\n", "download-size");
    reject(ok + "Content-Length: 134217729\r\n\r\n", "download-size");
    reject(ok + "Content-Length: 9999999999999999999999999999\r\n\r\n", "download-size");
    reject(ok + "Content-Length: 22\r\nContent-Length: 22\r\n\r\n", "download-framing");
    reject(ok + "Content-Length: 22\r\nTransfer-Encoding: chunked\r\n\r\n", "download-framing");
    reject(ok + "Transfer-Encoding: chunked\r\nContent-Length: 22\r\n\r\n", "download-framing");
    reject(ok + "Transfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n", "download-framing");
    reject(ok + "Transfer-Encoding: gzip, chunked\r\n\r\n", "download-transfer-encoding");
    reject(ok + "Content-Encoding: gzip\r\n\r\n", "download-content-encoding");
    reject(ok + "Content-Range: bytes 1-10/20\r\n\r\n", "download-range");
    reject(ok + "Content-Length: 1234\r\n\r\n" + bytes, "download-truncated-body");
    reject(fixed(bytes) + "extra", "download-excess");
    reject(chunked(bytes) + "extra", "download-excess");
    const string chunks = chunk_header;
    for (auto size : {"", " 1", "0x10", "+a", "-1", "g", "12z", "a;", "a;ext=\"", "a;ext="})
        reject(chunks + size + "\r\n", "download-chunk-size");
    reject(chunks + string(1100, '0') + "\r\n", "download-chunk-limit");
    reject(chunks + "8000001\r\n", "download-size");
    reject(chunks + "FFFFFFFFFFFFFFFFFF\r\n", "download-size");
    reject(chunks + "1\r\nx\r\n8000000\r\n", "download-size");
    reject(chunks + "3\r\nab", "download-truncated-body");
    reject(chunks + "1\r\nx\ry\n", "download-chunk-crlf");
    reject(chunks + "1\r\nx\r\n", "download-truncated-chunk");
    reject(chunks + "0\r\n", "download-truncated-trailer");
    reject(chunks + "0\r\nContent-Length: 25\r\n\r\n", "download-trailer");
    reject(chunks + "0\r\nTransfer-Encoding: identity\r\n\r\n", "download-trailer");
    reject(chunks + "0\r\nX: " + string(16500, 'a') + "\r\n\r\n", "download-trailer-limit");
    reject(chunks + "0\r\n\r\n", "download-size");
    reject(fixed(sample("mismatch")), "pack-sha1");
    Wire connecting;
    connecting.stall_connect = true;
    expect_failure(connecting, sha, "download-connect-timeout");
    CHECK(connecting.now == 8000);
    Wire sending;
    sending.stall_send = true;
    expect_failure(sending, sha, "download-request-timeout");
    CHECK(sending.now == 3000);
    Wire reset(ok + "\r\n" + bytes);
    reset.broken = true;
    expect_failure(reset, sha, "download-io");
    Wire stalled(ok + "\r\n" + bytes);
    stalled.stall = true;
    expect_failure(stalled, sha, "download-timeout");
    CHECK(stalled.now == 12000);
    Wire slow(fixed(bytes));
    slow.piece = 1;
    slow.step = 1000;
    expect_failure(slow, sha, "download-timeout");
    CHECK(slow.now == 120000);
    Wire early;
    expect_failure(early, sha, "cancelled", true);
    CHECK(!PackTransferTest::lookups);
    Wire during(fixed(bytes));
    during.split = during.replies.front().size() - 1;
    PackTransfer transfer(origin);
    ServerPack out;
    during.cancel = &transfer;
    CHECK(transfer.prepare(url, sha));
    run(transfer, out, during);
    CHECK(View(transfer.error()) == "cancelled" && transfer.received() == bytes.size() - 1);
    CHECK(temp.count() == 0);
}

void origins() {
    Temp temp;
    const auto bytes = sample(), sha = digest(bytes);
    for (auto ip : {0x00010203u, 0x0a000001u, 0x64400000u, 0x647fffffu, 0x7f000001u, 0xa9fea9feu,
                    0xac100000u, 0xac1fffffu, 0xc0000001u, 0xc0000201u, 0xc0586301u, 0xc0a80101u,
                    0xc6120000u, 0xc613ffffu, 0xc6336401u, 0xcb007101u, 0xe0000000u, 0xf0000001u}) {
        PackTransferTest::ip = ip;
        Wire wire;
        expect_failure(wire, sha, "download-address");
        CHECK(!wire.opened);
    }
    PackTransferTest::ip = 0xffffffffu;
    Wire dns;
    expect_failure(dns, sha, "download-dns");
    PackTransferTest::ip = 0x5db8d822;
    const string moved = "HTTP/1.1 302 Found\r\nLocation: ";
    for (auto location : {"//other.invalid/p", "/\\other.invalid/", "/a#fragment", "relative",
                          "https://packs.example.invalid:8080/p", "http://packs.example.invalid:80/p",
                          "http://packs.example.invalid/p", "http://packs.example.invalid:8080@host/p",
                          "http://other.invalid:8080/p", "http://127.0.0.1:8080/p"}) {
        Wire wire(moved + location + "\r\n\r\n");
        expect_failure(wire, sha, "download-redirect-origin");
        CHECK(wire.opened == 1);
    }
    Wire no_location("HTTP/1.1 307 Temporary Redirect\r\n\r\n");
    expect_failure(no_location, sha, "download-redirect-location");
    Wire duplicate(moved + "/x\r\nLocation: /y\r\n\r\n");
    expect_failure(duplicate, sha, "download-redirect-location");
    Wire loop;
    loop.replies.assign(4, moved + "/loop\r\n\r\n");
    expect_failure(loop, sha, "download-redirect-limit");
    CHECK(loop.opened == 4 && PackTransferTest::lookups == 1);
    Wire redirect;
    redirect.replies = {moved + "/two\r\nSet-Cookie: ignored=1\r\n\r\nignored",
                        "HTTP/1.1 307 Moved\r\nLocation: http://packs.example.invalid:8080/three\r\n\r\n",
                        "HTTP/1.1 308 Permanent\r\nLocation: /last?q=2\r\n\r\n", chunked(bytes)};
    redirect.piece = 1;
    verify(redirect, sha, bytes.size());
    CHECK(redirect.requests.size() == 4 && redirect.requests[1].starts_with("GET /two HTTP/1.1\r\n"));
    CHECK(redirect.requests.back().starts_with("GET /last?q=2 HTTP/1.1\r\nHost: packs.example.invalid:8080\r\n"));
    for (size_t n = 1; n < redirect.requests.size(); ++n) {
        CHECK(redirect.requests[n].find("redacted-test") == string::npos);
        CHECK(redirect.requests[n].find("Cookie") == string::npos);
    }
    CHECK(fs::remove(temp.file(sha)));
    Wire standard;
    standard.replies = {"HTTP/1.1 301 New\r\nLocation: http://packs.example.invalid:80/b\r\n\r\n",
                        "HTTP/1.1 303 See Other\r\nLocation: /c\r\n\r\n", fixed(bytes)};
    standard.port = 80;
    verify(standard, sha, bytes.size(), false, "http://packs.example.invalid/a");
}
void disk_cache() {
    Temp temp;
    const auto a = sample("A"), b = sample("B"), ha = digest(a), hb = digest(b);
    const auto legacy = temp.dir / "legacy.pack", fa = temp.file(ha), fb = temp.file(hb);
    write_file(legacy, a);
    const auto old = info(legacy);
    Wire hit;
    verify(hit, ha, a.size(), true);
    CHECK(!hit.opened && contents(fa) == a && contents(legacy) == a);
    CHECK(info(fa).st_ino != old.st_ino && (info(fa).st_mode & 0777) == 0400);
    CHECK(info(legacy).st_ino == old.st_ino && info(legacy).st_mode == old.st_mode);
    Wire different(fixed(b));
    verify(different, hb, b.size());
    CHECK(temp.count() == 3 && contents(fa) == a && contents(fb) == b && contents(legacy) == a);
    const auto before = info(fb);
    Wire reuse;
    verify(reuse, hb, b.size(), true, "http://packs.example.invalid:8080/independent-request");
    CHECK(!reuse.opened && info(fb).st_ino == before.st_ino);
    CHECK(fs::remove(fb));
    write_file(fb, a);
    Wire wrong(fixed(a));
    expect_failure(wrong, hb, "pack-sha1");
    CHECK(contents(fb) == a && temp.count() == 3);
    Wire repair(chunked(b));
    verify(repair, hb, b.size());
    CHECK(contents(fb) == b && contents(fa) == a && contents(legacy) == a);
    CHECK(fs::remove(legacy));
    write_file(legacy, b);
    Wire still_a;
    verify(still_a, ha, a.size(), true);
    CHECK(contents(fa) == a && contents(legacy) == b);
    // Concurrent workers have separate requests but share the same cache directory.
    CHECK(fs::remove(fa) && fs::remove(fb) && fs::remove(legacy));
    auto worker = [](const string& data) {
        PackTransfer t(origin);
        ServerPack pack;
        Wire wire(chunked(data));
        CHECK(t.prepare(url, digest(data)));
        run(t, pack, wire);
        CHECK(t.state() == PackTransfer::ready && pack.digest_hex() == digest(data));
    };
    std::thread first(worker, a), second(worker, b), third(worker, a);
    first.join();
    second.join();
    third.join();
    CHECK(temp.count() == 2 && contents(fa) == a && contents(fb) == b);

    // A failed replacement must not clear the current mapping or leave partial files.
    PackTransfer current(origin), replacement(origin);
    ServerPack mounted;
    Wire hit_again, truncated(fixed(sample("next")).substr(0, 90));
    CHECK(current.prepare(url, ha));
    run(current, mounted, hit_again);
    CHECK(current.cached(mounted) && fs::remove(fa));
    CHECK(replacement.prepare(url, digest(sample("next"))));
    run(replacement, mounted, truncated);
    CHECK(replacement.state() == PackTransfer::failed && current.cached(mounted));
    Buffer image;
    CHECK(mounted.read(asset, image, 1024) && image.size == 1 && image.data[0] == 'A');
    CHECK(temp.count() == 1 && contents(fb) == b);
}
void disk_limit() {
    // Force a real short write followed by EFBIG, without filling the host disk.
    Temp temp;
    const auto a = sample(string(70000, 'x')), sha = digest(a);
    const auto file = temp.file(sha);
    write_file(file, "old");
    const auto old = info(file).st_ino;
    Wire wire(fixed(a));
    struct rlimit original{};
    CHECK(getrlimit(RLIMIT_FSIZE, &original) == 0);
    auto limit = original;
    limit.rlim_cur = 4096;
    const auto previous = std::signal(SIGXFSZ, SIG_IGN);
    CHECK(previous != SIG_ERR && setrlimit(RLIMIT_FSIZE, &limit) == 0);
    expect_failure(wire, sha, "download-disk-full");
    CHECK(setrlimit(RLIMIT_FSIZE, &original) == 0 && std::signal(SIGXFSZ, previous) != SIG_ERR);
    CHECK(temp.count() == 1 && info(file).st_ino == old && contents(file) == "old");
    Wire retry(fixed(a));
    verify(retry, sha, a.size());
    CHECK(temp.count() == 1 && contents(file) == a);
}
void competing_publication() {
    Temp temp;
    const auto bytes = sample(), sha = digest(bytes);
    const auto path = temp.file(sha);
    for (bool repair : {false, true}) {
        if (repair) write_file(path, sample("wrong"));
        // Both miss the original. The second request finishes before the first
        // receives its response. Its verified inode must survive publication.
        ino_t winner = 0;
        Wire first(fixed(bytes));
        first.on_first_read = [&] {
            Wire second(chunked(bytes));
            verify(second, sha, bytes.size());
            winner = info(path).st_ino;
        };
        verify(first, sha, bytes.size());
        CHECK(temp.count() == 1 && winner && info(path).st_ino == winner && contents(path) == bytes);
        CHECK(fs::remove(path));
    }
    const auto target = temp.dir / "other";
    write_file(target, "untouched");
    Wire late_link(fixed(bytes));
    late_link.on_first_read = [&] { fs::create_symlink(target, path); };
    expect_failure(late_link, sha, "download-cache-unsafe");
    CHECK(fs::is_symlink(path) && contents(target) == "untouched" && temp.count() == 2);
}
void privacy() {
    Temp temp;
    const auto a = sample(), sha = digest(a);
    const auto file = temp.file(sha), legacy = temp.dir / "legacy.pack";
    auto reject = [&](View error) {
        Wire wire(fixed(a));
        expect_failure(wire, sha, error);
        CHECK(!PackTransferTest::lookups && !wire.opened);
    };
    CHECK(unsetenv("ASTRA_PACK_DIR") == 0);
    reject("download-cache-dir");
    Temp::use("relative");
    reject("download-cache-dir");
    Temp::use(temp.dir);
    CHECK(chmod(temp.dir.c_str(), 0755) == 0);
    reject("download-cache-dir");
    CHECK(chmod(temp.dir.c_str(), 0700) == 0);
    const auto link = temp.dir / "link";
    fs::create_directory_symlink(temp.dir, link);
    Temp::use(link.string() + "/");
    reject("download-cache-dir");
    Temp::use(temp.dir);
    CHECK(fs::remove(link));
    write_file(legacy, a);
    fs::create_symlink(legacy, file);
    reject("download-cache-unsafe");
    CHECK(fs::is_symlink(file) && contents(legacy) == a && fs::remove(file));
    fs::create_hard_link(legacy, file);
    reject("download-cache-unsafe");
    CHECK(contents(legacy) == a && fs::remove(file));
    CHECK(mkfifo(file.c_str(), 0600) == 0);
    reject("download-cache-unsafe");
    CHECK(fs::remove(file));
    write_file(file, a, 0644);
    reject("download-cache-unsafe");
    CHECK(fs::remove(file) && fs::remove(legacy));
    const auto other = temp.dir / "other";
    write_file(other, a);
    fs::create_symlink(other, legacy);
    Wire load(fixed(a));
    verify(load, sha, a.size());
    CHECK(fs::is_symlink(legacy) && contents(other) == a && contents(file) == a && temp.count() == 3);
}

void zip_checks() {
    Temp temp;
    auto reject = [&](const string& bytes, View why) {
        Wire wire(fixed(bytes));
        expect_failure(wire, digest(bytes), why); // Correct transport SHA-1, bad archive.
        CHECK(temp.count() == 0);
    };
    for (int descriptor : {0, 1, 2}) {
        Zip z;
        z.add("pack.mcmeta", meta, true, descriptor);
        z.add(asset, "sprite", false, descriptor);
        auto bytes = z.bytes();
        Wire wire(chunked(bytes));
        verify(wire, digest(bytes), bytes.size());
        CHECK(fs::remove(temp.file(digest(bytes))));
        auto corrupt = bytes;
        corrupt.at(41) ^= 0x20;
        reject(corrupt, "pack-metadata");
        if (descriptor) {
            bytes[z.local.size() - 1] ^= 1;
            reject(bytes, "pack-descriptor");
        }
    }
    Zip z;
    z.add("pack.mcmeta", meta);
    const auto second = z.local.size(), next_record = z.central.size();
    z.add(asset, "image");
    const auto data = z.bytes();
    const size_t directory = z.local.size(), end = data.size() - 22;
    reject(string(100, 'x'), "pack-eocd");
    reject(data.substr(0, data.size() - 1), "pack-eocd");
    auto flip = [&](size_t pos, View why) {
        auto broken = data;
        broken.at(pos) ^= 1;
        reject(broken, why);
    };
    flip(end + 4, "pack-directory");
    flip(end + 12, "pack-directory");
    flip(directory, "pack-central");
    flip(directory + 8, "pack-record");
    flip(directory + 10, "pack-record");
    flip(directory + 46, "pack-local");
    flip(second, "pack-local");
    flip(second + 6, "pack-local");
    flip(second + 8, "pack-local");
    flip(second + 14, "pack-local");
    flip(second + 26, "pack-local");
    flip(second + 28, "pack-span");
    flip(directory - 1, "pack-crc");
    auto oversized = data;
    put32(oversized, directory + next_record + 42, 0xffffffff);
    reject(oversized, "pack-local");
    auto overlap = data;
    const auto len = uint32_t(directory - 41);
    for (auto off : {size_t(18), size_t(22), directory + 20, directory + 24}) put32(overlap, off, len);
    auto crc = uint32_t(crc32(0, reinterpret_cast<const Bytef*>(overlap.data() + 41), len));
    put32(overlap, 14, crc);
    put32(overlap, directory + 16, crc);
    reject(overlap, "pack-overlap");
    Zip missing;
    missing.add(asset, "sprite");
    reject(missing.bytes(), "pack-manifest");
    Zip bad;
    bad.add("pack.mcmeta", "{}");
    reject(bad.bytes(), "pack-format");
    // A tiny decoded manifest cannot force a huge mapped input into the resident set.
    Zip padded;
    padded.add("pack.mcmeta", meta, true);
    string empty_blocks;
    for (int i = 0; i < 27000; ++i) empty_blocks.append("\0\0\0\xff\xff", 5);
    padded.local.insert(41, empty_blocks);
    put32(padded.local, 18, uint32_t(padded.local.size() - 41));
    put32(padded.central, 20, uint32_t(padded.local.size() - 41));
    reject(padded.bytes(), "pack-metadata");
    Zip dup = z;
    dup.add(asset, "sprite");
    reject(dup.bytes(), "pack-duplicate");
    for (auto path : {"../bad", "/absolute", "a/../b", "C:/unsafe", "a\\bad", "a//b"}) {
        Zip unsafe = z;
        unsafe.add(path, "data");
        reject(unsafe.bytes(), "pack-path");
    }
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && View(argv[1]) == "--large") {
        large();
        return 0;
    }
    CHECK(argc == 1);
    preparation();
    fragmentation();
    bad_responses();
    origins();
    disk_cache();
    disk_limit();
    competing_publication();
    privacy();
    zip_checks();
    std::puts("Offline HTTP, origin, timeouts, cancellation, private cache, concurrency and ZIP checks passed");
    return 0;
}
