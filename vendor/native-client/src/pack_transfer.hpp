#pragma once
#include "server_pack.hpp"
#include "tcp_transport.hpp"
#include "endpoint_policy.hpp"
#include <atomic>
#include <string>

namespace mc {
// One GET per connection. Redirects stay on the original host, port and IP.
// Call run() on a worker. Only consume output after observing a terminal state.
class PackTransfer {
  public:
    explicit PackTransfer(const TcpEndpoint& origin = {}) : origin_(origin) {}
    enum State { idle, downloading, ready, failed };
    bool prepare(std::string_view url, std::string_view sha1);
    void run(ServerPack& output);
    void cancel() { cancelled_ = true; }
    State state() const { return state_.load(); }
    size_t received() const { return received_; }
    size_t expected() const { return expected_; }
    const char* error() const { return error_; }
    // The requested SHA-1 from successful prepare() until reset(), even on failure.
    std::string digest_hex() const;
    bool cached(const ServerPack& p) const { return state() != idle && p.matches(digest_); }
    void reset();

  private:
    friend struct PackTransferTest; // The offline test supplies the transport and resolver.
    struct Source {
        TcpSystem& system;
        const IoClock& clock;
        bool (*resolve)(const char* host, uint32_t& ipv4);
    };
    const TcpEndpoint origin_;
    Sha1 digest_{};
    std::atomic<State> state_{idle};
    std::atomic<bool> cancelled_{false};
    std::atomic<size_t> received_{0}, expected_{0};
    const char* error_ = "";
    char http_error_[32]{};
    std::string request_;
    uint16_t port_ = 0;
    void run_with(ServerPack& output, const Source& source);
    const char* fetch(ServerPack& output, const Source& source);
};
} // namespace mc
