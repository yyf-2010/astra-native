#pragma once
#include "live_wire.hpp"
#include <map>
#include <string>
#include "dialog.hpp"
#include "chat.hpp"
#include "pack_layers.hpp"
#include "tcp_transport.hpp"
#include "compression.hpp"
#include "compression_writer.hpp"
#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#else
#include <thread>
#endif

namespace mc::live {
enum class Phase { login, configuration, play };
struct Statistics {
    Phase phase = Phase::login;
    size_t packets = 0, heartbeats = 0, pings = 0, ignored = 0, reconfigured = 0, tx_packets = 0;
    size_t wire_peak = 0, decoded_peak = 0, lease_peak = 0;
    uint64_t received = 0, sent = 0, elapsed_ms = 0, play_ms = 0;
    // Per-report maxima, not totals. A write can be part of tick or decode.
    struct Latency {
        unsigned read = 0, write = 0, decode = 0, tick = 0, report = 0;
        unsigned backlog_ms = 0, backlog_bytes = 0;
    } latency;
    int last_id = -1, io_error = 0;
    const char* end = "";
    CompressionError framing = CompressionError::none;
};
struct Events {
    virtual ~Events() = default;
    virtual void notice(const char* type, const char* message) = 0;
    virtual void stats(const Statistics& m, size_t pack_received, size_t pack_length) = 0;
    virtual void reset(const ServerPack* pack) = 0;
    virtual void set_pack(const ServerPack* pack) = 0;
    virtual void player_uuid(const uint8_t*) {}
    virtual PlayHandling accept(int id, const uint8_t* data, size_t size, const Registry& registry,
                                PlayReply reply) = 0;
    virtual bool tick(PlayReply reply) = 0;
    virtual bool dialog_input(Dialog::Input&) { return false; }
    virtual bool chat_input(ChatRequest&) { return false; }
    virtual bool quit() = 0;
};

// Bound alternating proxy transfers, without limiting time in a playable world.
// Opaque identifiers are signatures of registry size/shape, never hostnames.
struct TransferGuard {
    uint64_t prior[4]{}, last_ms = 0;
    unsigned count = 0;
    bool cycling(uint64_t now, uint64_t signature) {
        if (now - last_ms > 45000) count = 0;
        last_ms = now;
        bool repeated = count == 4 && signature == prior[0] && prior[0] == prior[2] &&
                        prior[1] == prior[3] && prior[0] != prior[1];
        for (unsigned j = 1; j < 4; ++j) prior[j - 1] = prior[j];
        prior[3] = signature;
        if (count < 4) ++count;
        return repeated;
    }
};
// Single-connection owner. The I/O task alone writes the socket and all game
// state. A worker downloads a mandatory resource pack without starving pings.
struct Handoff {
    std::map<std::string,std::string> cookies;
    std::string target;
};
class Client {
  public:
    Client(Events& e, ServerPack& cache, TcpClientTransport& io, const IoClock& clock)
        : events_(e), pack_(cache), tcp_(io), clock_(clock) {}
    ~Client();
    Handoff* handoff = nullptr;
    TcpEndpoint pack_origin{}; // Empty until explicitly enabled by the caller.
    bool private_dialogs = false;
    Statistics run(const TcpEndpoint&, std::string_view virtual_host, std::string_view nick,
                   uint64_t limit_ms, bool transferred = false);

  private:
    struct Alloc final : ReceiveAllocator {
        void* allocate(size_t n) noexcept override { return external_alloc(n); }
        void release(void* p, size_t) noexcept override { external_free(p); }
    };
    Events& events_;
    ServerPack& pack_;
    TcpClientTransport& tcp_;
    const IoClock& clock_;
    Alloc allocator_;
    ReceiveBudget budget_{allocator_, ReceiveBudget::hard_cap};
    CompressionFramer input_{&budget_, {524288, 2097152}};
    CompressionWriter output_;
    Registry registry_;
    TransferGuard transfers_;
    Dialog dialog_;
    ChatSession chat_;
    struct Counter { uint32_t count = 0, bytes = 0; };
    static constexpr unsigned packet_types = 0x8b;
    std::array<Counter, 3 * 2 * packet_types> traffic_{};
    void observe(bool outgoing, int id, size_t bytes);
    void report_traffic();
    Statistics m_;
    std::string_view nick_;
    uint8_t uuid_[16]{};
    bool loading_ = false, active_pack_ = false, expect_pack_ = false;
    bool compression_set_ = false, known_ = false;
    uint64_t started_ = 0, entered_ = 0;
    std::array<uint8_t, 8192> buffer_{};
    // The connection lives in external RAM. Keep the encoded stream in order
    // even if the socket accepts just the first bytes of a packet.
    std::array<uint8_t, 16384> outgoing_;
    size_t first_ = 0, end_ = 0;
    uint64_t pending_since_ = 0, retry_ = 0;
    bool batching_ = false;
    uint32_t ignored_[3][5]{};
    PackLayers layers_;
    ServerPack incoming_;
#ifdef ESP_PLATFORM
    std::atomic<bool> worker_running_{false};
#else
    std::thread worker_;
#endif
    bool start_worker();
    void join_worker();
    bool check_transfer();
    bool resource(In&);
    void publish_packs();
    bool result(const PackLayers::Id&,uint8_t code);
    bool accept(const uint8_t*, size_t);
    bool login(int id, In& r);
    bool configuration(int id, In& r, const uint8_t* p, size_t n);
    bool redirect(In&);
    bool configure();
    bool settings();
    bool flush();
    bool enqueue(const uint8_t*, size_t);
    bool send(const uint8_t*, size_t);
    bool echo(In&, int, size_t);
    bool cookie(In&, int);
    bool ignore(int id, size_t bytes);
    void refresh(uint64_t now);
    bool fail(const char* why) {
        if (!*m_.end) m_.end = why;
        return false;
    }
    PlayReply reply() {
        return {this,
                [](void* c, const uint8_t* p, size_t n) { return static_cast<Client*>(c)->send(p, n); }};
    }
};
} // namespace mc::live
