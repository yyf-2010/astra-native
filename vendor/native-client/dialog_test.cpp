#include "live_client.hpp"
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>
using namespace mc;
using namespace mc::live;
namespace {
using Bytes = std::vector<uint8_t>;
void append(Bytes& out, const Bytes& in) {
    out.insert(out.end(), in.begin(), in.end());
}
Bytes raw(const std::string& text) {
    Bytes bytes{uint8_t(text.size() >> 8), uint8_t(text.size())};
    bytes.insert(bytes.end(), text.begin(), text.end());
    return bytes;
}
Bytes numeric(float v) {
    uint32_t i;
    std::memcpy(&i, &v, 4);
    return {uint8_t(i >> 24), uint8_t(i >> 16), uint8_t(i >> 8), uint8_t(i)};
}
Bytes named(uint8_t type, const std::string& name, const Bytes& bytes) {
    Bytes out{type};
    append(out, raw(name));
    append(out, bytes);
    return out;
}
Bytes tag(const std::string& name, const std::string& str) {
    return named(8, name, raw(str));
}
Bytes compound(std::initializer_list<Bytes> fields) {
    Bytes out;
    for (auto& x : fields)
        append(out, x);
    out.push_back(0);
    return out;
}
Bytes array(std::initializer_list<Bytes> elements) {
    Bytes out{10, 0, 0, 0, uint8_t(elements.size())};
    for (auto& x : elements)
        append(out, x);
    return out;
}
Bytes slider(std::string type = "minecraft:number_range") {
    return compound({tag("type", type), tag("label", "亮度"), tag("key", "light"),
                     named(5, "start", numeric(4)), named(5, "end", numeric(-2)),
                     named(5, "initial", numeric(1.25)), named(5, "step", numeric(.5))});
}
Bytes button(Bytes event) {
    return compound({tag("label", "更新"), named(10, "action", event)});
}
Bytes form(Bytes event, Bytes inputs = array({slider()})) {
    Bytes bytes{10};
    auto close = compound({tag("label", "返回")});
    append(
        bytes,
        compound({tag("type", "minecraft:multi_action"),
                  named(10, "title", compound({tag("text", "测试"), tag("command", "private-token")})),
                  named(9, "body",
                        array({compound({tag("type", "minecraft:plain_message"),
                                         tag("contents", "第一行\n第二行")})})),
                  named(9, "inputs", inputs), named(9, "actions", array({button(event), close}))}));
    return bytes;
}
struct Port : Events {
    std::string messages;
    unsigned current = 0;
    void notice(const char* name, const char* msg) override {
        messages += std::string(name) + " " + msg + "\n";
        if (std::string(name) == "DIALOG" && !std::strncmp(msg, "ready ", 6))
            assert(std::sscanf(msg, "ready %u", &current) == 1);
    }
    void stats(const Statistics&, size_t, size_t) override {}
    void reset(const ServerPack*) override {}
    void set_pack(const ServerPack*) override {}
    PlayHandling accept(int, const uint8_t*, size_t, const Registry&, PlayReply) override {
        return PlayHandling::unsupported;
    }
    bool tick(PlayReply) override { return true; }
    bool quit() override { return false; }
};
struct Replies {
    std::vector<Bytes> sent;
    PlayReply sink() {
        return {this, [](void* c, const uint8_t* data, size_t n) {
                    static_cast<Replies*>(c)->sent.emplace_back(data, data + n);
                    return true;
                }};
    }
};
using Outcome = Dialog::Result;
} // namespace
int main(int argc, char** argv) {
    Port port;
    Replies answers;
    Dialog d;
    auto open = [&](const Bytes& b, bool play = true) {
        return d.show({b.data(), b.size()}, play, port);
    };
    auto submit = [&](unsigned serial, const char* action) {
        Dialog::Input input;
        std::snprintf(input.line, sizeof(input.line), "%u %s", serial, action);
        return d.choose(input, answers.sink(), port);
    };
    {
        Bytes large{10};
        std::string paragraph;
        for (int j = 0; j < 310; ++j)
            paragraph += "字";
        append(large, compound({tag("type", "notice"), tag("title", "长表单"),
                                named(9, "body",
                                      array({compound({tag("contents", paragraph)}),
                                             compound({tag("contents", "第二段完整显示")})}))}));
        assert(open(large));
        std::string shown = port.messages;
        const std::string header = "\nDIALOG_BODY ";
        size_t pos;
        while ((pos = shown.find(header)) != std::string::npos)
            shown.erase(pos, header.size());
        assert(shown.find(paragraph + "第二段完整显示") != std::string::npos);
        d.close(port);
        port.messages.clear();
    }
    const Bytes fields = compound({named(1, "source", {42})});
    const auto event = compound({tag("type", "minecraft:dynamic/custom"), tag("id", "lab:slider"),
                                 named(10, "additions", fields)});
    const auto data = form(event);
    for (size_t i = 0; i < data.size(); i++) {
        assert(!d.show({data.data(), i}, true, port));
        assert(!d.active());
    }
    auto extra = data;
    extra.push_back(0);
    assert(!open(extra));
    assert(!open(form(event, array({slider(), slider()}))));
    assert(!open(form(event, array({slider("minecraft:text")}))));
    assert(!open(Bytes(16385)));
    auto copy = data;
    assert(open(copy) && port.current);
    std::fill(copy.begin(), copy.end(), 0xcd);
    assert(port.messages.find("private-token") == std::string::npos);
    assert(port.messages.find("lab:slider") == std::string::npos);
    assert(port.messages.find("DIALOG_TITLE 测试\n") != std::string::npos);
    assert(port.messages.find("第一行\nDIALOG_BODY 第二行") != std::string::npos);
    assert(port.messages.find("0 4 -2 1.25 0.5 亮度") != std::string::npos);
    assert(port.messages.find("0 custom 更新") != std::string::npos);
    assert(port.messages.find("1 close 返回") != std::string::npos);
    assert(d.active() && answers.sent.empty());
    for (auto x : {"0", "2 1.75", "0 NaN", "0 1.0", "0 4.25", "0 -2.25", "0 1.75 1", "0 1.75 ", "0 +inf",
                   "0 0x2", "0 1e512"}) {
        assert(submit(port.current, x) == Outcome::rejected);
        assert(d.active() && answers.sent.empty());
    }
    unsigned old = port.current;
    assert(submit(old, "0 -0.25") == Outcome::handled && !d.active());
    assert(submit(old, "0 1.75") == Outcome::rejected && answers.sent.size() == 1);
    // Lengths checked against the stock 1.21.11 server codec: this
    // compound uses 24 bytes including type and TAG_End, excluding size.
    Bytes expected{0x41, 10, 'l', 'a', 'b', ':', 's', 'l', 'i', 'd', 'e', 'r', 24, 10};
    append(expected, compound({named(1, "source", {42}), named(5, "light", numeric(-.25f))}));
    assert(answers.sent.back() == expected);
    assert(open(data, false));
    assert(submit(old, "0 1.75") == Outcome::rejected);
    assert(submit(port.current, "0 -0.25") == Outcome::handled);
    expected[0] = 8;
    assert(answers.sent.back() == expected);
    assert(open(data) && submit(port.current, "1 1.25") == Outcome::handled);
    assert(answers.sent.size() == 2 && !d.active());
    auto command = form(compound(
        {tag("type", "minecraft:dynamic/run_command"), tag("template", "/local set $(light)")}));
    assert(open(command, false));
    assert(submit(port.current, "0 1.25") == Outcome::rejected);
    assert(open(command));
    assert(port.messages.find("DIALOG_COMMAND 0 /local set $(light)") != std::string::npos);
    assert(submit(port.current, "0 1.75") == Outcome::handled);
    assert(answers.sent.size() == 3);
    const auto& sent = answers.sent.back();
    assert(sent[0] == 6 && sent[1] == 14 &&
           std::string(sent.begin() + 2, sent.end()) == "local set 1.75");
    for (auto action : {"open_url", "open_file", "copy_to_clipboard", "show_dialog", "other"}) {
        auto untrusted = form(compound({tag("type", action), tag("url", "no")}));
        assert(open(untrusted));
        assert(submit(port.current, "0 1.25") == Outcome::rejected);
    }
    assert(open(form(compound({tag("type", "run_command"), tag("command", "/test\n/hidden")}))));
    assert(submit(port.current, "0 1.25") == Outcome::rejected);
    assert(open(form(compound({tag("type", "custom"), tag("id", "a:b")}), array({}))));
    assert(submit(port.current, "0") == Outcome::handled);
    assert(answers.sent.back() == Bytes({0x41, 3, 'a', ':', 'b', 1, 0}));
    assert(open(data));
    d.close(port);
    assert(!d.active() && submit(port.current, "0 1.25") == Outcome::rejected);
    assert(answers.sent.size() == 4);
    const auto note = compound({tag("note", std::string(200, 'a'))});
    const auto big_button = compound({tag("type", "custom"), tag("id", "lab:slider"),
                                      named(10, "payload", note)});
    assert(open(form(big_button, array({}))));
    assert(submit(port.current, "0") == Outcome::handled);
    // 211 bytes require a two-byte VarInt.
    Bytes big{0x41, 10, 'l', 'a', 'b', ':', 's', 'l', 'i', 'd', 'e', 'r', 0xd3, 1, 10};
    append(big, note);
    assert(answers.sent.back() == big);
    for (unsigned bytes : {116u, 117u}) {
        // Crossing the 127/128 boundary changes the length field, not the tag.
        auto additions = compound({tag("note", std::string(bytes - 12, 'q'))});
        assert(open(form(compound({tag("type", "dynamic/custom"), tag("id", "a:b"),
                                   named(10, "additions", additions)}))));
        assert(submit(port.current, "0 1.75") == Outcome::handled);
        const auto& packet = answers.sent.back();
        assert(packet[5] == (bytes == 116 ? 127 : 128));
        if (bytes == 117) assert(packet[6] == 1);
        assert(packet.size() == (bytes == 116 ? 6 + 127 : 7 + 128));
    }
    if (argc == 2 && !std::strcmp(argv[1], "--codec-vectors")) {
        // Synthetic forms only. Exclude the phase-specific packet ID.
        for (auto& packet : answers.sent) {
            if (packet[0] != 0x41 && packet[0] != 8) continue;
            for (size_t i = 1; i < packet.size(); ++i) std::printf("%02x", unsigned(packet[i]));
            std::puts("");
        }
        return 0;
    }
    std::puts("Dialog lifecycle, bounded NBT, manual numeric choices and exact replies passed");
}
