#include "pack_transfer.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace mc {
namespace {
using View = std::string_view;
constexpr size_t max_headers = 16384, block_size = 32768;

// An origin-form redirect or a full HTTP URL. Never inherit a query, credentials
// or headers from a response, and never interpret a network-path reference.
bool make_request(View url, const TcpEndpoint& origin, uint16_t& port, std::string& request) {
    if (!origin.port || !valid_pack_host(origin.address) || url.empty() || url.size()>2048) return false;
    for (unsigned char c : url)
        if (c < 33 || c >= 127 || c == '#' || c == '\\') return false;
    if (url.starts_with("http://")) {
        url.remove_prefix(7);
        const auto slash = url.find('/');
        if (slash == url.npos) return false;
        const auto authority = url.substr(0, slash);
        if (authority!=origin.address+":"+std::to_string(origin.port) &&
            !(origin.port==80 && authority==origin.address)) return false;
        url.remove_prefix(slash);
    } else if (!port) return false; // Only redirects may have a relative path.
    if (!url.starts_with('/') || url.starts_with("//")) return false;
    port=origin.port;
    std::fill(request.begin(), request.end(), 0);
    request = "GET ";
    request += url;
    request += " HTTP/1.1\r\nHost: ";
    request += origin.address;
    if (port != 80) request += ":"+std::to_string(port);
    request += "\r\nUser-Agent: AstraP4/1\r\nConnection: close\r\nAccept-Encoding: identity\r\n\r\n";
    return true;
}
bool resolve_storage(const char* storage, uint32_t& ip) {
    addrinfo hints{}, *list = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(storage, nullptr, &hints, &list) != 0) return false;
    bool found = false;
    for (auto* ai = list; ai; ai = ai->ai_next) {
        if (ai->ai_family != AF_INET || ai->ai_addrlen < sizeof(sockaddr_in)) continue;
        ip = ntohl(reinterpret_cast<sockaddr_in*>(ai->ai_addr)->sin_addr.s_addr);
        found = true;
        break;
    }
    freeaddrinfo(list);
    return found;
}
bool public_ipv4(uint32_t ip) {
    // Exclude local, shared, link-local, documentation, benchmark, multicast
    // and reserved ranges. The numeric address is pinned across all redirects.
    const unsigned a = ip >> 24, b = (ip >> 16) & 255, c = (ip >> 8) & 255;
    if (!a || a == 10 || a == 127 || a >= 224) return false;
    if (a == 100 && b >= 64 && b <= 127) return false;
    if (a == 169 && b == 254) return false;
    if (a == 172 && b >= 16 && b <= 31) return false;
    if (a == 192 && (b == 168 || (!b && (c == 0 || c == 2)) || (b == 88 && c == 99))) return false;
    if (a == 198 && (b == 18 || b == 19 || (b == 51 && c == 100))) return false;
    return !(a == 203 && b == 0 && c == 113);
}

struct File {
    int fd = -1;
    File() = default;
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    ~File() { close(); }
    bool close() { return fd < 0 || ::close(std::exchange(fd, -1)) == 0; }
};
struct Entry {
    File file;
    size_t size = 0;
    dev_t device{};
    ino_t inode{};
};
bool private_file(const struct stat& st) {
    const auto mode = st.st_mode & 07777;
    return S_ISREG(st.st_mode) && st.st_uid == geteuid() && (mode == 0400 || mode == 0600) && st.st_nlink == 1;
}
const char* disk_error(const char* fallback) {
    return errno == ENOSPC || errno == EDQUOT || errno == EFBIG ? "download-disk-full" : fallback;
}

// The directory descriptor anchors all lookups, temporary writes and publication.
// No writable reopen, in-place repair or rename of the legacy archive.
struct Cache {
    File dir, pending;
    std::string temp;
    size_t size = 0, used = 0;
    char block[block_size];

    ~Cache() {
        if (!temp.empty()) unlinkat(dir.fd, temp.c_str(), 0);
    }
    bool open_directory() {
        const char* env = std::getenv("ASTRA_PACK_DIR");
        if (!env || *env != '/') return false;
        std::string path(env);
        while (path.size() > 1 && path.back() == '/') path.pop_back();
        if (path.ends_with("/.") || path.ends_with("/..")) return false;
        dir.fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st{};
        return dir.fd >= 0 && !fstat(dir.fd, &st) && S_ISDIR(st.st_mode) &&
               st.st_uid == geteuid() && !(st.st_mode & 077);
    }
    const char* lookup(const char* name, Entry& entry) const {
        struct stat st{};
        if (fstatat(dir.fd, name, &st, AT_SYMLINK_NOFOLLOW) < 0)
            return errno == ENOENT ? nullptr : "download-cache-stat";
        if (!private_file(st)) return "download-cache-unsafe";
        entry.file.fd = openat(dir.fd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (entry.file.fd < 0 || fstat(entry.file.fd, &st)) return "download-cache-open";
        // A concurrent repair may have unlinked the old, invalid inode.
        if (!st.st_nlink) return nullptr;
        if (!private_file(st)) return "download-cache-unsafe";
        entry.device = st.st_dev;
        entry.inode = st.st_ino;
        if (st.st_size >= 22 && uint64_t(st.st_size) <= ServerPack::max_archive)
            entry.size = size_t(st.st_size);
        return nullptr;
    }
    const char* start() {
        static std::atomic<unsigned> sequence{0};
        for (unsigned attempt = 0; attempt < 64; ++attempt) {
            auto name = ".pack-" + std::to_string(getpid()) + "-" + std::to_string(sequence++) + ".tmp";
            pending.fd = openat(dir.fd, name.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (pending.fd >= 0) {
                temp = std::move(name);
                return nullptr;
            }
            if (errno != EEXIST) return disk_error("download-cache-create");
        }
        return "download-cache-create";
    }
    const char* flush() {
        for (size_t off = 0; off < used;) {
            const auto n = write(pending.fd, block + off, used - off);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return disk_error("download-cache-write");
            off += size_t(n);
        }
        used = 0;
        return nullptr;
    }
    const char* append(View bytes) {
        if (bytes.size() > ServerPack::max_archive - size) return "download-size";
        while (!bytes.empty()) {
            const size_t n = std::min(bytes.size(), sizeof(block) - used);
            std::memcpy(block + used, bytes.data(), n);
            used += n;
            size += n;
            bytes.remove_prefix(n);
            if (used == sizeof(block)) {
                if (auto err = flush()) return err;
            }
        }
        return nullptr;
    }
    const char* copy(int fd, size_t length, const std::atomic<bool>& cancelled) {
        while (size < length) {
            if (cancelled) return "cancelled";
            const auto n = read(fd, block, std::min(sizeof(block), length - size));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return "download-cache-read";
            used = size_t(n);
            size += used;
            if (auto err = flush()) return err;
        }
        return nullptr;
    }
    const char* seal() {
        if (auto err = flush()) return err;
        if (fchmod(pending.fd, 0400) || fsync(pending.fd)) return disk_error("download-cache-sync");
        struct stat st{};
        if (fstat(pending.fd, &st) || !private_file(st) || st.st_size != off_t(size))
            return "download-cache-size";
        return nullptr;
    }
    const char* publish(const std::string& name, const Entry& original, Entry& winner,
                        const std::atomic<bool>& cancelled) {
        // Serialize only the final directory check and rename across processes.
        // Never hold the lock during network I/O, hashing or ZIP validation.
        for (unsigned attempt = 0; flock(dir.fd, LOCK_EX | LOCK_NB); ++attempt) {
            if (cancelled) return "cancelled";
            if ((errno != EWOULDBLOCK && errno != EINTR) || attempt >= 1000) return "download-cache-lock";
            usleep(1000);
        }
        struct Unlock {
            int fd;
            ~Unlock() { flock(fd, LOCK_UN); }
        } unlock{dir.fd};
        if (cancelled) return "cancelled";
        if (auto err = lookup(name.c_str(), winner)) return err;
        if (winner.size && (winner.device != original.device || winner.inode != original.inode))
            return nullptr; // Revalidate the peer's inode after releasing the lock.
        winner.size = 0;
        struct stat verified{}, named{};
        if (fstat(pending.fd, &verified) || fstatat(dir.fd, temp.c_str(), &named, AT_SYMLINK_NOFOLLOW) ||
            !private_file(named) || named.st_dev != verified.st_dev || named.st_ino != verified.st_ino ||
            named.st_size != off_t(size)) return "download-cache-unsafe";
        if (!pending.close()) return disk_error("download-cache-close");
        if (renameat(dir.fd, temp.c_str(), dir.fd, name.c_str()))
            return disk_error("download-cache-publish");
        temp.clear();
        return nullptr;
    }
};

bool named(View field, View match) {
    return field.size() == match.size() && !strncasecmp(field.data(), match.data(), field.size());
}
bool token_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           View("!#$%&'*+-.^_`|~").find(char(c)) != View::npos;
}
void spaces(View& s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
}
bool field(View line, View& name, View& value) {
    const auto colon = line.find(':');
    if (!colon || colon == line.npos) return false;
    name = line.substr(0, colon);
    if (!std::all_of(name.begin(), name.end(), token_char)) return false;
    value = line.substr(colon + 1);
    spaces(value);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
    return true;
}
bool chunk_extensions(View s) {
    auto token = [&]() {
        const auto n = size_t(std::find_if_not(s.begin(), s.end(), token_char) - s.begin());
        s.remove_prefix(n);
        return n != 0;
    };
    spaces(s);
    while (!s.empty()) {
        if (s.front() != ';') return false;
        s.remove_prefix(1);
        spaces(s);
        if (!token()) return false;
        spaces(s);
        if (!s.starts_with('=')) continue;
        s.remove_prefix(1);
        spaces(s);
        if (s.starts_with('"')) {
            s.remove_prefix(1);
            while (!s.empty() && s.front() != '"') {
                if (s.front() == '\\') s.remove_prefix(1);
                if (s.empty()) return false;
                s.remove_prefix(1);
            }
            if (s.empty()) return false;
            s.remove_prefix(1);
        } else if (!token()) return false;
        spaces(s);
    }
    return true;
}
bool redirect(unsigned code) {
    return code == 301 || code == 302 || code == 303 || code == 307 || code == 308;
}
struct Response {
    unsigned code = 0;
    bool chunked = false;
    size_t length = 0; // Zero means close-delimited unless chunked.
    std::string location;
};

// Keep unread bytes between lines, payloads and trailers. A timeout with a
// partial transport read still carries data; only IoCode::eof ends a close body.
class HttpReader {
    TcpClientTransport& tcp;
    const IoClock& clock;
    const std::atomic<bool>& cancelled;
    uint64_t end, last;
    uint8_t block[block_size];
    View input;
    std::string line;

    const char* refill() {
        while (input.empty()) {
            if (cancelled) return "cancelled";
            const auto now = clock.now_ms();
            const auto limit = std::min(end, last + 12000);
            if (now >= limit) return "download-timeout";
            const auto io = tcp.read_some(block, sizeof(block), std::min(limit, now + 250));
            if (cancelled) return "cancelled";
            if (clock.now_ms() >= limit) return "download-timeout";
            if (io.code == IoCode::eof) break;
            if (io.code != IoCode::progress && io.code != IoCode::timeout) return "download-io";
            if (io.count) {
                last = clock.now_ms();
                input = View(reinterpret_cast<const char*>(block), io.count);
            }
        }
        return nullptr;
    }
    const char* read_line(size_t& budget, const char* truncated, const char* too_long) {
        line.clear();
        for (;;) {
            if (auto err = refill()) return err;
            if (input.empty()) return truncated;
            const auto lf = input.find('\n');
            const auto take = lf == input.npos ? input.size() : lf + 1;
            if (take > budget) return too_long;
            budget -= take;
            line.append(input.data(), take);
            input.remove_prefix(take);
            if (lf != input.npos) break;
        }
        if (!line.ends_with("\r\n")) return "download-crlf";
        line.resize(line.size() - 2);
        for (unsigned char c : line)
            if ((c < 32 && c != '\t') || c == 127) return "download-control";
        return nullptr;
    }
    const char* payload(Cache& cache, std::atomic<size_t>& received, size_t count, bool to_eof) {
        while (to_eof || count) {
            if (auto err = refill()) return err;
            if (input.empty()) return to_eof ? nullptr : "download-truncated-body";
            const size_t n = to_eof ? input.size() : std::min(input.size(), count);
            if (auto err = cache.append(input.substr(0, n))) return err;
            input.remove_prefix(n);
            received = cache.size;
            if (!to_eof) count -= n;
        }
        return nullptr;
    }
    const char* chunks(Cache& cache, std::atomic<size_t>& received) {
        size_t framing = 8 * 1024 * 1024;
        for (;;) {
            size_t budget = std::min<size_t>(framing, 1024);
            const size_t before = budget;
            if (auto err = read_line(budget, "download-truncated-chunk", "download-chunk-limit")) return err;
            framing -= before - budget;
            size_t n = 0;
            const auto end = line.data() + line.size();
            const auto r = std::from_chars(line.data(), end, n, 16);
            if (r.ec == std::errc::result_out_of_range || n > ServerPack::max_archive - cache.size)
                return "download-size";
            if (r.ec != std::errc{} || !chunk_extensions(View(r.ptr, size_t(end - r.ptr))))
                return "download-chunk-size";
            if (!n) break;
            if (auto err = payload(cache, received, n, false)) return err;
            budget = 2;
            if (auto err = read_line(budget, "download-truncated-chunk", "download-chunk-crlf")) return err;
            if (framing < 2) return "download-chunk-limit";
            framing -= 2;
        }
        size_t budget = max_headers;
        for (;;) {
            if (auto err = read_line(budget, "download-truncated-trailer", "download-trailer-limit")) return err;
            if (line.empty()) return nullptr;
            View name, value;
            if (!field(line, name, value) || named(name, "Content-Length") || named(name, "Transfer-Encoding") ||
                named(name, "Content-Encoding") || named(name, "Content-Range") || named(name, "Host") ||
                named(name, "Connection") || named(name, "Trailer") || named(name, "Location"))
                return "download-trailer";
        }
    }

  public:
    HttpReader(TcpClientTransport& tcp, const IoClock& clock, const std::atomic<bool>& cancelled, uint64_t end)
        : tcp(tcp), clock(clock), cancelled(cancelled), end(end), last(clock.now_ms()) {}
    const char* headers(Response& response) {
        size_t budget = max_headers;
        auto next = [&]() { return read_line(budget, "download-truncated-header", "download-header-limit"); };
        for (unsigned interim = 0;; ++interim) {
            if (auto err = next()) return err;
            const bool http11 = line.starts_with("HTTP/1.1 ");
            if ((!http11 && !line.starts_with("HTTP/1.0 ")) || line.size() < 12 ||
                (line.size() > 12 && line[12] != ' ')) return "download-status";
            const auto result = std::from_chars(line.data() + 9, line.data() + 12, response.code);
            if (result.ec != std::errc{} || result.ptr != line.data() + 12 ||
                response.code < 100 || response.code > 599) return "download-status";
            const bool info = response.code == 100 || response.code == 102 || response.code == 103;
            if (info && interim >= 4) return "download-interim-limit";
            if (!info && !redirect(response.code) && response.code != 200) return nullptr;
            bool encoding = false;
            for (;;) {
                if (auto err = next()) return err;
                if (line.empty()) break;
                View name, value;
                if (!field(line, name, value)) return "download-header";
                if (info) continue;
                if (redirect(response.code)) {
                    if (named(name, "Location")) {
                        if (!response.location.empty() || value.empty()) return "download-redirect-location";
                        response.location = value;
                    }
                    continue;
                }
                if (named(name, "Content-Length")) {
                    if (response.chunked || response.length) return "download-framing";
                    const auto last = value.data() + value.size();
                    const auto r = std::from_chars(value.data(), last, response.length);
                    if (r.ec == std::errc::result_out_of_range || response.length > ServerPack::max_archive)
                        return "download-size";
                    if (r.ec != std::errc{} || r.ptr != last) return "download-length";
                    if (response.length < 22) return "download-size";
                } else if (named(name, "Transfer-Encoding")) {
                    if (response.chunked || response.length) return "download-framing";
                    if (!http11 || !named(value, "chunked")) return "download-transfer-encoding";
                    response.chunked = true;
                } else if (named(name, "Content-Encoding")) {
                    if (encoding || !named(value, "identity")) return "download-content-encoding";
                    encoding = true;
                } else if (named(name, "Content-Range")) return "download-range";
            }
            if (!info) return nullptr;
        }
    }
    const char* body(const Response& response, Cache& cache, std::atomic<size_t>& received) {
        auto err = response.chunked ? chunks(cache, received)
                                    : payload(cache, received, response.length, !response.length);
        if (err) return err;
        if (!input.empty()) return "download-excess";
        if (cache.size < 22) return "download-size";
        return nullptr;
    }
};
} // namespace

void PackTransfer::reset() {
    cancelled_ = false;
    received_ = 0;
    expected_ = 0;
    error_ = "";
    state_ = idle;
    port_ = 0;
    digest_ = {};
    std::fill(request_.begin(), request_.end(), 0);
    request_.clear();
}
std::string PackTransfer::digest_hex() const {
    return state() != idle ? ServerPack::hex(digest_) : std::string{};
}
bool PackTransfer::prepare(std::string_view url, std::string_view hex) {
    if (state() != idle) return false;
    Sha1 digest{};
    if (!parse_sha1(hex, digest)) {
        error_ = "download-invalid-sha1";
        return false;
    }
    if (!make_request(url, origin_, port_, request_)) {
        error_ = "download-url";
        return false;
    }
    error_ = "";
    digest_ = digest;
    state_ = downloading;
    return true;
}
const char* PackTransfer::fetch(ServerPack& output, const Source& source) {
    if (cancelled_) return "cancelled";
    Cache cache;
    if (!cache.open_directory()) return "download-cache-dir";
    const std::string name = digest_hex() + ".pack";
    Entry original;
    ServerPack candidate;
    auto publish = [&]() -> const char* {
        if (cancelled_) return "cancelled";
        if (auto err = cache.seal()) return err;
        if (!candidate.mount_file(cache.pending.fd, cache.size, digest_, cancelled_)) return candidate.error();
        if (cancelled_) return "cancelled";
        Entry winner;
        if (auto err = cache.publish(name, original, winner, cancelled_)) return err;
        if (winner.size) {
            if (!candidate.mount_file(winner.file.fd, winner.size, digest_, cancelled_)) return candidate.error();
            if (cancelled_) return "cancelled";
        }
        output = std::move(candidate);
        return nullptr;
    };
    for (bool legacy : {false, true}) {
        Entry old;
        auto& entry = legacy ? old : original;
        if (auto err = cache.lookup(legacy ? "legacy.pack" : name.c_str(), entry)) {
            if (legacy) continue; // Never modify or follow an unsafe legacy entry.
            return err;
        }
        if (!entry.size) continue;
        if (!candidate.mount_file(entry.file.fd, entry.size, digest_, cancelled_)) {
            if (View(candidate.error()) == "pack-sha1") continue;
            return candidate.error();
        }
        if (cancelled_) return "cancelled";
        if (!legacy) {
            output = std::move(candidate);
            return nullptr;
        }
        // A distinct inode keeps a writable old cache from changing a mounted pack.
        candidate.clear();
        if (auto err = cache.start()) return err;
        if (auto err = cache.copy(entry.file.fd, entry.size, cancelled_)) return err;
        return publish();
    }

    if (cancelled_) return "cancelled";
    const auto& clock = source.clock;
    const uint64_t end = clock.now_ms() + 120000;
    uint32_t ip = 0;
    if (!source.resolve(origin_.address.c_str(), ip)) return "download-dns";
    if (!public_ipv4(ip)) return "download-address";
    in_addr addr{htonl(ip)};
    char numeric[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &addr, numeric, sizeof(numeric))) return "download-address";
    const TcpEndpoint server{numeric, port_};
    for (unsigned hops = 0;; ++hops) {
        if (cancelled_) return "cancelled";
        if (clock.now_ms() >= end) return "download-timeout";
        TcpClientTransport tcp(source.system, clock);
        const auto connected = tcp.connect(server, std::min(end, clock.now_ms() + 8000));
        if (cancelled_) return "cancelled";
        if (connected.code == IoCode::timeout) return "download-connect-timeout";
        if (connected.code != IoCode::progress) return "download-connect";
        const auto sent = tcp.write_all(reinterpret_cast<const uint8_t*>(request_.data()), request_.size(),
                                        std::min(end, clock.now_ms() + 3000));
        if (cancelled_) return "cancelled";
        if (sent.code == IoCode::timeout) return "download-request-timeout";
        if (sent.code != IoCode::progress) return "download-request";
        HttpReader reader(tcp, clock, cancelled_, end);
        Response response;
        if (auto err = reader.headers(response)) return err;
        if (redirect(response.code)) {
            if (hops >= 3) return "download-redirect-limit";
            if (response.location.empty()) return "download-redirect-location";
            if (!make_request(response.location, origin_, port_, request_)) return "download-redirect-origin";
            continue;
        }
        if (response.code != 200) {
            std::snprintf(http_error_, sizeof(http_error_), "download-http-%03u", response.code);
            return http_error_;
        }
        if (auto err = cache.start()) return err;
        expected_ = response.length;
        if (auto err = reader.body(response, cache, received_)) return err;
        tcp.close();
        if (clock.now_ms() >= end) return "download-timeout";
        expected_ = cache.size;
        return publish();
    }
}
void PackTransfer::run_with(ServerPack& output, const Source& source) {
    if (state() != downloading) return;
    const char* err = fetch(output, source);
    std::fill(request_.begin(), request_.end(), 0);
    request_.clear();
    error_ = err ? err : "";
    state_ = err ? failed : ready;
}
void PackTransfer::run(ServerPack& output) {
    PosixTcpSystem system(1); // Lower network priority than the game connection.
    SteadyIoClock clock;
    run_with(output, {system, clock, resolve_storage});
}
} // namespace mc
