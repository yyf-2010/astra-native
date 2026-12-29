#include "flight_stage.h"
#include "live_client.hpp"
#include <cstdio>
#include <cstring>
#include <new>

namespace mc::live {
Client::~Client() {
    layers_.cancel();
    join_worker();
}
bool Client::start_worker() {
#ifdef ESP_PLATFORM
    worker_running_ = true;
    auto worker = [](void* arg) {
        auto* self = static_cast<Client*>(arg);
        self->layers_.current().transfer->run(self->incoming_);
        self->worker_running_ = false;
        vTaskDelete(nullptr);
    };
    if (xTaskCreatePinnedToCore(worker, "pack", 12288, this, 3, nullptr, 0) != pdPASS) {
        worker_running_ = false;
        return false;
    }
#else
    try {
        auto* transfer=layers_.current().transfer.get();
        worker_ = std::thread([this,transfer] { transfer->run(incoming_); });
    } catch (const std::system_error&) { return false; }
#endif
    return true;
}
void Client::join_worker() {
#ifdef ESP_PLATFORM
    while (worker_running_)
        vTaskDelay(1);
#else
    if (worker_.joinable()) worker_.join();
#endif
}
bool Client::flush() {
    if (!end_) return true;
    const auto start = clock_.now_ms();
    if (start - pending_since_ >= 4000) return fail("write-timeout");
    if (start < retry_) return true;
    // Never poll for a writable socket on the simulation path. Yield on the
    // first EAGAIN, or after a short slice of positive partial writes.
    auto now = start;
    do {
        const auto io = tcp_.write_some(outgoing_.data() + first_, end_ - first_);
        const auto done = clock_.now_ms();
        auto& t = m_.latency;
        t.write = std::max(t.write, unsigned(done - now));
        if (retry_) t.backlog_ms = std::max(t.backlog_ms, unsigned(done - pending_since_));
        if (done - pending_since_ >= 4000) return fail("write-timeout");
        if (io.code == IoCode::would_block) break;
        if (io.code != IoCode::progress) {
            m_.io_error = io.native_error;
            return fail("write");
        }
        first_ += io.count;
        if (first_ == end_) {
            first_ = end_ = 0;
            retry_ = 0;
            return true;
        }
        now = done;
    } while (now - start < 4);
    m_.latency.backlog_bytes = std::max(m_.latency.backlog_bytes, unsigned(end_ - first_));
    retry_ = clock_.now_ms() + 5;
    return true;
}
bool Client::enqueue(const uint8_t* data, size_t size) {
    if (!end_) pending_since_ = clock_.now_ms();
    if (size > outgoing_.size() - end_) {
        if (size > outgoing_.size() - (end_ - first_)) return fail("write-full");
        std::memmove(outgoing_.data(), outgoing_.data() + first_, end_ - first_);
        end_ -= first_;
        first_ = 0;
    }
    std::memcpy(outgoing_.data() + end_, data, size);
    end_ += size;
    return batching_ || flush();
}
bool Client::send(const uint8_t* p, size_t n) {
    if (!output_.write(p, n, [&](const uint8_t* data, size_t size) { return enqueue(data, size); }))
        return fail("encode");
    ++m_.tx_packets;
    In head{p,n};
    int32_t id;
    if (head.count(id,0x8a)) observe(true,id,n);
    return true;
}
void Client::observe(bool outgoing, int id, size_t bytes) {
    // No payloads, dialog traffic, cookies, rules or credential lengths.
    if (m_.phase == Phase::configuration &&
        (outgoing ? (id==1 || id>=8) : (id==0 || id==10 || id>=17))) return;
    if (m_.phase == Phase::play &&
        (outgoing ? (id==0x14 || id==0x41) : (id==0x15 || id==0x76 || id>=0x89))) return;
    if (m_.phase == Phase::login && id==(outgoing ? 4 : 5)) return;
    if (unsigned(m_.phase) >= 3 || unsigned(id) >= packet_types) return;
    auto& stat = traffic_[(2*unsigned(m_.phase)+unsigned(outgoing))*packet_types+id];
    ++stat.count;
    if (!(outgoing && m_.phase==Phase::play && (id==6 || id==7)))
        stat.bytes += uint32_t(bytes);
}
void Client::report_traffic() {
    // One bounded report per second, even during large chunk transfers.
    std::string report;
    for (int phase=0; phase<3; ++phase) {
        for (int tx=0; tx<2; ++tx) {
            for (int id=0; id<=0x8a; ++id) {
                auto& stat = traffic_[(2*phase+tx)*packet_types+id];
                if (!stat.count) continue;
                char row[64];
                std::snprintf(row,sizeof(row),"%d %d %d %u %u;",phase,tx,id,stat.count,stat.bytes);
                report += row;
                stat = {};
            }
        }
    }
    if (!report.empty()) events_.notice("WIRE",report.c_str());
}
bool Client::result(const PackLayers::Id& id,uint8_t code) {
    Out<18> msg(m_.phase == Phase::play ? 0x30 : 6);
    msg.append(id.data(), id.size());
    msg.byte(code);
    return msg.send(reply());
}
bool Client::resource(In& in) {
    if (in.n < 16) return fail("bad-pack-offer");
    PackLayers::Id id;
    std::memcpy(id.data(), in.p, 16);
    in.skip(16);
    std::string_view url, hash;
    bool prompt,required;
    if (!in.string(url, 8192) || !in.string(hash, 40) || !in.flag(required) || !in.flag(prompt) ||
        (prompt && !in.nbt()) || in.n)
        return fail("bad-pack-offer");
    const auto accepted=expect_pack_ ? layers_.push(id,required,url,hash,pack_origin) : PackLayers::Admission::unsupported;
    if (accepted!=PackLayers::Admission::accepted) {
        events_.notice("PACK",accepted==PackLayers::Admission::full ?
                       "declined layer limit" : "declined unsupported origin or hash");
        return result(id,1) && (!required || fail("required-pack-unsupported"));
    }
    return result(id,3) && check_transfer();
}
void Client::publish_packs() {
    active_pack_=layers_.top_is(pack_.digest_hex());
    if (m_.phase==Phase::play) events_.set_pack(active_pack_ ? &pack_ : nullptr);
    events_.notice("PACK_LAYERS",layers_.digests().c_str());
}
bool Client::check_transfer() {
    if (loading_) {
        const auto& job=layers_.current();
        if (job.transfer->state()==PackTransfer::downloading) return true;
        join_worker();
        loading_=false;
        if (layers_.discarded()) {
            incoming_.clear();
            layers_.finish(false);
        } else if (job.transfer->state()!=PackTransfer::ready) {
            events_.notice("PACK",job.transfer->error());
            if (!result(job.id,2)) return false;
            if (job.required) return fail("required-pack-failed");
            layers_.finish(false);
        } else {
            char summary[136];
            snprintf(summary,sizeof(summary),"%s bytes=%zu entries=%zu sprites=%zu sha1=ok",
                     job.transfer->received() ? "mounted" : "disk-cache",
                     incoming_.bytes(),incoming_.entries(),incoming_.gui_count());
            events_.notice("PACK",summary);
            if (active_pack_) events_.set_pack(nullptr);
            pack_=std::move(incoming_);
            const auto id=job.id;
            layers_.finish(true);
            publish_packs();
            if (!result(id,4) || !result(id,0)) return false;
        }
    }
    while (layers_.next()) {
        const auto& job=layers_.current();
        if (job.transfer->cached(pack_)) {
            events_.notice("PACK","verified-cache");
            const auto id=job.id;
            layers_.finish(true);
            publish_packs();
            if (!result(id,4) || !result(id,0)) return false;
        } else if (start_worker()) {
            loading_=true;
            events_.notice("PACK","loading");
            break;
        } else {
            if (!result(job.id,2)) return false;
            if (job.required) return fail("pack-worker");
            layers_.finish(false);
        }
    }
    return true;
}
bool Client::echo(In& r, int id, size_t n) {
    if (r.n != n) return fail("bad-echo");
    Out<9> msg(id);
    msg.append(r.p, n);
    return msg.send(reply());
}
bool Client::cookie(In& r, int id) {
    std::string_view key;
    if (!r.string(key, 255) || key.empty() || r.n) return fail("bad-cookie");
    Out<5500> response(id);
    response.string(key);
    if (handoff) {
        const auto item = handoff->cookies.find(std::string(key));
        if (item != handoff->cookies.end()) {
            response.byte(1);
            response.var(int32_t(item->second.size()));
            response.append(item->second.data(),item->second.size());
            return response.send(reply());
        }
    }
    response.byte(0);
    return response.send(reply());
}
bool Client::ignore(int id, size_t n) {
    if (id < 0 || id >= 160) return fail("unknown-packet");
    ++m_.ignored;
    auto& word = ignored_[int(m_.phase)][id / 32];
    auto mask = uint32_t(1) << (id % 32);
    if (!(word & mask)) {
        word |= mask;
        char b[64];
        snprintf(b, sizeof(b), "phase=%d id=%02x length=%zu", int(m_.phase), id, n);
        events_.notice("SKIP", b);
    }
    return true;
}
bool Client::settings() {
    Out<32> info(0);
    info.string("zh_cn");
    const uint8_t preferences[] = {4, 0, 1, 127, 1, 0, 0, 2};
    info.append(preferences, sizeof(preferences));
    Out<64> brand(2);
    brand.string("minecraft:brand");
    brand.string("AstraP4");
    return info.send(reply()) && brand.send(reply());
}
bool Client::redirect(In& r) {
    std::string_view host;
    int32_t port;
    if (!r.string(host,255) || host.empty() || !r.count(port,65535) || !port || r.n ||
        host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != host.npos)
        return fail("bad-transfer");
    char target[280];
    snprintf(target,sizeof(target),"%.*s:%d",int(host.size()),host.data(),port);
    if (handoff && m_.phase == Phase::configuration) handoff->target = target;
    events_.notice("TRANSFER",target);
    return fail("transfer-requires-user");
}
bool Client::configure() {
    dialog_.close(events_);
    m_.phase = Phase::configuration;
    registry_.~Registry();
    new (&registry_) Registry;
    known_ = false;
    std::memset(ignored_, 0, sizeof(ignored_));
    events_.notice("STAGE", "configuration");
    return settings();
}
bool Client::login(int id, In& r) {
    if (id == 0) {
        std::string_view reason;
        if (r.string(reason, 65535) && !r.n) {
            Text plain;
            plain.add(reason);
            events_.notice("KICK", plain.value);
        }
        return fail("login-disconnect");
    }
    if (id == 1) return fail("online-account-required");
    if (id == 4) {
        int32_t transaction;
        std::string_view channel;
        if (!r.var(transaction) || !r.string(channel, 256)) return fail("login-plugin");
        Out<8> msg(2);
        msg.var(transaction);
        msg.byte(0);
        return msg.send(reply());
    }
    if (id == 5) return cookie(r, 4);
    if (id != 2 || r.n < 16) return fail("login-packet");
    const auto* assigned_uuid = r.p;
    bool renamed_uuid = std::memcmp(assigned_uuid, uuid_, 16) != 0;
    r.skip(16);
    std::string_view name, v;
    int32_t properties;
    if (!r.string(name, 16) || name != nick_ || !r.count(properties, 64)) return fail("profile");
    while (properties--) {
        bool sig;
        if (!r.string(v, 512) || !r.string(v) || !r.flag(sig) || (sig && !r.string(v)))
            return fail("property");
    }
    if (r.n) return fail("profile-trailing");
    if (renamed_uuid) events_.notice("PROFILE", "server assigned UUID");
    events_.player_uuid(assigned_uuid);
    return signal(reply(), 3) && configure();
}
bool Client::configuration(int id, In& r, const uint8_t* p, size_t n) {
    int32_t count;
    std::string_view s;
    switch (id) {
    case 0:
        return cookie(r, 1);
    case 3: {
        if (r.n) return fail("early-config-finish");
        char report[128];
        snprintf(report, sizeof(report), "registries=%zu bytes=%zu tag_ids=%zu", registry_.count,
                 registry_.bytes, registry_.tags);
        events_.notice("REGISTRY", report);
        const uint64_t signature = (uint64_t(registry_.bytes) << 24) |
                                   (uint64_t(registry_.tags) << 7) | registry_.count;
        if (transfers_.cycling(clock_.now_ms(), signature))
            return fail("transfer-loop");
        if (!signal(reply(), 3)) return false;
        dialog_.close(events_);
        m_.phase = Phase::play;
        entered_ = clock_.now_ms();
        events_.reset(active_pack_ ? &pack_ : nullptr);
        events_.notice("STAGE", "play");
        return true;
    }
    case 6:
        chat_ = {};
        return r.n == 0 || fail("reset-chat");
    case 7:
    case 13:
        return registry_.accept(p, n) || fail("registry");
    case 10:
        if (!r.string(s,255) || s.empty() || !r.count(count,5120) || r.n != size_t(count))
            return fail("bad-cookie");
        if (handoff && handoff->cookies.size()<8)
            handoff->cookies[std::string(s)] = std::string(reinterpret_cast<const char*>(r.p), r.n);
        return true;
    case 11:
        return redirect(r);
    case 12:
        if (!r.count(count, 128)) return fail("feature-flags");
        while (count--)
            if (!r.string(s, 256)) return fail("feature");
        return !r.n || fail("features-trailing");
    case 14:
        if (known_ || !r.count(count, 128)) return fail("known-packs");
        while (count--)
            for (int j = 0; j < 3; ++j)
                if (!r.string(s, 256)) return fail("known-pack");
        if (r.n) return fail("known-packs-trailing");
        known_ = true;
        {
            const uint8_t none[] = {7, 0};
            return send(none, sizeof(none));
        }
    case 19:
        if (!private_dialogs && r.string(s)) {
            Text rules;
            rules.add(s);
            events_.notice("RULES", rules.value);
        }
        return fail("rules-require-user");
    default:
        return (id >= 0 && id <= 18) ? ignore(id, n) : fail("unknown-config");
    }
}
bool Client::accept(const uint8_t* p, size_t n) {
    In r{p, n};
    int32_t id;
    if (!r.count(id, 0x8a)) return fail("bad-id");
    observe(false,id,n);
    ++m_.packets;
    m_.last_id = id;
    m_.decoded_peak = std::max(m_.decoded_peak, n);
    if (m_.phase == Phase::login) {
        if (id != 3) return login(id, r);
        if (compression_set_ || !input_.accept_login_set_compression(
                                    CompressionPhase::login, CompressionDirection::clientbound, p, n))
            return fail("set-compression");
        output_.threshold(input_.threshold());
        compression_set_ = true;
        return true;
    }
    const bool play = m_.phase == Phase::play;
    if (id == (play ? 0x18 : 1)) {
        std::string_view name;
        if (!r.string(name, 256)) return fail("channel");
        if (name != "minecraft:brand") {
            if (name == "minecraft:register" || name == "minecraft:unregister") {
                // Only report a count, never forward arbitrary plugin data.
                unsigned channels = r.n ? 1 : 0;
                for (size_t i = 0; i < r.n; ++i) channels += r.p[i] == 0;
                char summary[64];
                snprintf(summary, sizeof(summary), "%s channels=%u", name == "minecraft:register" ?
                        "register" : "unregister", channels);
                events_.notice("PLUGIN", summary);
                return true;
            }
            return ignore(id, n);
        }
        if (!r.string(name, 1024) || r.n) return ignore(id, n);
        Text brand;
        brand.add(name.substr(0, 128));
        events_.notice("BRAND", brand.value);
        return true;
    }
    if (id == (play ? 0x8a : 18)) {
        int32_t ref = 0;
        Text t;
        dialog_.close(events_);
        if ((play && !r.count(ref, 65536)) || ref) return ignore(id, n);
        if (dialog_.show(r,play,events_,private_dialogs)) return true;
        if (private_dialogs) return ignore(id,n);
        events_.notice("DIALOG_INFO","preview-only");
        if (!t.dialog(r)) return ignore(id,n);
        if (t.length) events_.notice("TEXT", t.value);
        return true;
    }
    if (id == (play ? 0x89 : 17)) {
        if (r.n) return ignore(id,n);
        dialog_.close(events_);
        return true;
    }
    if (id == (play ? 0x2b : 4)) {
        if (!echo(r, play ? 0x1b : 4, 8)) return false;
        ++m_.heartbeats;
        return true;
    }
    if (id == (play ? 0x3b : 5)) {
        if (!echo(r, play ? 0x2c : 5, 4)) return false;
        ++m_.pings;
        return true;
    }
    if (id == (play ? 0x20 : 2)) {
        Text text;
        events_.notice("KICK", text.component(r) ? text.value : "unreadable reason");
        return fail("server-disconnect");
    }
    if (id == (play ? 0x4f : 9)) return resource(r);
    if (id == (play ? 0x4e : 8)) {
        bool one;
        if (!r.flag(one) || r.n != (one ? 16 : 0)) return fail("remove-pack");
        PackLayers::Id removed{};
        if (one) std::memcpy(removed.data(),r.p,16);
        if (layers_.pop(one ? &removed : nullptr)) publish_packs();
        return true;
    }
    if (!play) return configuration(id, r, p, n);
    if (id == 0x3f || id == 0x21) {
        if (chat_.receive(r, id==0x3f, events_, reply())) return true;
        return !*m_.end && ignore(id,n);
    }
    if (id == 0x15) return cookie(r, 0x14);
    if (id == 0x7f) return redirect(r);
    if (id == 0x74) {
        if (r.n) return fail("reconfigure");
        ++m_.reconfigured;
        m_.play_ms += clock_.now_ms() - entered_;
        entered_ = 0;
        events_.reset(nullptr);
        return signal(reply(), 0x0f) && configure();
    }
    if (id == 0x84) return registry_.accept(p, n) || fail("play-tags");
    switch (events_.accept(id, p, n, registry_, reply())) {
    case PlayHandling::accepted:
        return true;
    case PlayHandling::malformed: {
        char why[64];
        snprintf(why,sizeof(why),"play id=%02x length=%zu",id,n);
        events_.notice("FAULT",why);
        return fail("play-decode");
    }
    case PlayHandling::unsupported:
        return ignore(id, n);
    }
    return false;
}
void Client::refresh(uint64_t now) {
    m_.wire_peak = input_.wire_peak();
    m_.lease_peak = budget_.peak;
    m_.received = tcp_.received();
    m_.sent = tcp_.sent();
    m_.elapsed_ms = now - started_;
    Statistics sample = m_;
    if (entered_) sample.play_ms += now - entered_;
    report_traffic();
    const auto& transfer=layers_.current().transfer;
    events_.stats(sample,transfer ? transfer->received() : 0,transfer ? transfer->expected() : 0);
    m_.latency = {};
}
Statistics Client::run(const TcpEndpoint& endpoint, std::string_view host, std::string_view nick,
                       uint64_t limit_ms, bool transferred) {
    nick_ = nick;
    started_ = clock_.now_ms();
    expect_pack_ = pack_origin.port && valid_pack_host(pack_origin.address);
    auto loop = [&]() {
        if (!valid_nick(nick) || host.empty() || host.size() > 255 || host.find('\0') != host.npos)
            return fail("identity");
        auto c = tcp_.connect(endpoint, started_ + 8000);
        if (c.code != IoCode::progress) {
            m_.io_error = c.native_error;
            return fail("connect");
        }
        events_.notice("STAGE", "login");
        Out<272> hello(0);
        hello.var(774);
        hello.string(host);
        hello.byte(uint8_t(endpoint.port >> 8));
        hello.byte(uint8_t(endpoint.port));
        hello.var(transferred ? 3 : 2);
        offline_uuid(nick, uuid_);
        Out<36> auth(0);
        auth.string(nick);
        auth.append(uuid_, 16);
        if (!hello.send(reply()) || !auth.send(reply())) return false;
        uint64_t last = clock_.now_ms(), tick = last, stat = last;
        const auto service_tick = [&](uint64_t now) {
            if (now >= tick) {
                Dialog::Input choice;
                if (events_.dialog_input(choice)) {
                    auto result = dialog_.choose(choice,reply(),events_);
                    if (result==Dialog::Result::send_error) return fail("dialog-write");
                    if (result==Dialog::Result::rejected) events_.notice("DIALOG_ERROR","invalid");
                }
                if (m_.phase == Phase::play) {
                    ChatRequest item;
                    if (events_.chat_input(item)) {
                        if (dialog_.active())
                            events_.notice("TALK_ERROR",std::to_string(item.id).c_str());
                        else if (!chat_.submit(item,events_,reply())) return fail("chat-write");
                    }
                    // All frames produced by one input sample share a write.
                    batching_ = true;
                    flight_stage(0,3);
                    const bool ok = events_.tick(reply());
                    flight_stage(0,4);
                    batching_ = false;
                    if (!ok) return fail("game-tick");
                    if (!flush()) return false;
                }
                m_.latency.tick = std::max(m_.latency.tick, unsigned(clock_.now_ms() - now));
                tick = now > tick + 100 ? now + 50 : tick + 50;
            }
            return true;
        };
        while (!events_.quit()) {
            auto now = clock_.now_ms();
            if (limit_ms && now - started_ >= limit_ms) return fail("time-limit");
            if (now - last >= 35000) return fail("read-timeout");
            if (!flush() || !check_transfer() || !service_tick(now)) return false;
            if (now >= stat) {
                const auto start = clock_.now_ms();
                refresh(now);
                m_.latency.report = unsigned(clock_.now_ms() - start);
                stat = now + 1000;
            }
            const auto before = clock_.now_ms();
            auto until = std::min<uint64_t>(tick, before + 25);
            if (end_) until = std::min(until, retry_);
            flight_stage(0,1);
            auto io = tcp_.read_some(buffer_.data(), buffer_.size(), until);
            flight_stage(0,2);
            const auto received = clock_.now_ms();
            m_.latency.read = std::max(m_.latency.read, unsigned(received - before));
            // A read completed right on the deadline still owns valid bytes.
            if (io.count) {
                last = received;
                // A single read may contain many compressed chunks. Service
                // input only at packet boundaries and never re-enter feed().
                auto start = received;
                if (!input_.feed(buffer_.data(), io.count, [&](const uint8_t* d, size_t k) {
                        flight_stage(0,2);
                        if (!accept(d, k)) return false;
                        auto end = clock_.now_ms();
                        m_.latency.decode = std::max(m_.latency.decode, unsigned(end - start));
                        if (m_.phase == Phase::play && end >= tick) {
                            if (!service_tick(end)) return false;
                            end = clock_.now_ms();
                        }
                        start = end;
                        return true;
                    }))
                    return fail("framing");
                m_.latency.decode = std::max(m_.latency.decode, unsigned(clock_.now_ms() - start));
            }
            if (io.code == IoCode::eof) return fail(input_.at_packet_boundary() ? "eof" : "truncated");
            if (io.code != IoCode::progress && io.code != IoCode::timeout) {
                m_.io_error = io.native_error;
                return fail("read");
            }
        }
        return fail("user");
    };
    loop();
    dialog_.close(events_);
    tcp_.close();
    layers_.cancel();
    join_worker();
    auto end = clock_.now_ms();
    if (entered_) {
        m_.play_ms += end - entered_;
        entered_ = 0;
    }
    m_.framing = input_.error();
    refresh(end);
    return m_;
}
} // namespace mc::live
