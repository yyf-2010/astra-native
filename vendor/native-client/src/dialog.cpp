#include "dialog.hpp"
#include "live_client.hpp"
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mc::live {
namespace {
using Tag = Dialog::Tag;
using Name = std::string_view;
std::atomic<unsigned> sequence{0};

bool read(In& in, uint8_t type, Tag& tag) {
    tag = {type, in};
    if (!in.payload(type)) return false;
    tag.body.n -= in.n;
    return true;
}

Tag get(Tag root, Name key) {
    if (root.type != 10) return {};
    In r = root.body;
    uint8_t type;
    Name name;
    Tag value;
    while (r.byte(type) && type) {
        if (!r.tag_string(name) || !read(r, type, value)) return {};
        if (name == key) return value;
    }
    return {};
}
Name string(Tag tag) {
    Name s;
    return tag.type == 8 && tag.body.tag_string(s) && tag.body.n == 0 ? s : Name{};
}
Name type_of(Tag tag) {
    auto name = string(get(tag, "type"));
    if (name.substr(0, 10) == "minecraft:") name.remove_prefix(10);
    return name;
}
bool number(Tag t, float& f) {
    In& in = t.body;
    if (t.type == 5) return in.real(f);
    if (t.type == 3) {
        int32_t i;
        if (!in.fixed(i)) return false;
        f = float(i);
    } else if (t.type == 1 && in.n == 1)
        f = float(int8_t(in.p[0]));
    else if (t.type == 2 && in.n == 2)
        f = float(int16_t(in.p[0] * 256 + in.p[1]));
    else if (t.type == 6 && in.n == 8) {
        uint64_t bits = 0;
        for (size_t i = 0; i < 8; i++)
            bits = bits * 256 + in.p[i];
        double d;
        std::memcpy(&d, &bits, 8);
        if (!std::isfinite(d) || std::abs(d) > 1e30) return false;
        f = float(d);
    } else
        return false;
    return std::isfinite(f);
}
template <typename F> bool list(Tag tag, int32_t cap, F each) {
    In r = tag.body;
    uint8_t element;
    int32_t count;
    if (tag.type != 9 || !r.byte(element) || !r.fixed(count) || count < 0 || count > cap) return false;
    while (count--) {
        Tag item;
        if (!read(r, element, item) || !each(item)) return false;
    }
    return !r.n;
}
bool key_valid(Name key, bool identifier) {
    if (key.empty() || key.size() > (identifier ? 200u : 64u)) return false;
    bool colon = false;
    for (char c : key) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-')
            continue;
        if (!identifier && c >= 'A' && c <= 'Z') continue;
        if (identifier && c == '/') continue;
        if (identifier && c == ':' && !colon) {
            colon = true;
            continue;
        }
        return false;
    }
    return true;
}

// Extract display text only. Ignore hover data, styling and click events.
// A protocol component may be longer than a UART line. Stream the body one
// UTF-8 segment at a time, with a separate record for each paragraph. Keep
// the interactive controls disabled if a component could not be rendered.
struct Display {
    Text& line;
    Events* ui;
    bool complete = true;
    unsigned emitted = 0;
    void flush() {
        if (ui && line.length) {
            if (emitted >= 128)
                complete = false;
            else
                ui->notice("DIALOG_BODY", line.value);
            ++emitted;
            line.length = 0;
            line.value[0] = 0;
        }
    }
    void add(Name s) {
        while (!s.empty() && complete) {
            size_t room = sizeof(line.value) - 1 - line.length;
            if (room < 8 && s.size() > room) {
                if (!ui) {
                    complete = false;
                    return;
                }
                flush();
                continue;
            }
            size_t n = std::min(s.size(), room);
            if (n < s.size()) {
                if (!ui) {
                    complete = false;
                    return;
                }
                while (n && (uint8_t(s[n]) & 0xc0) == 0x80)
                    --n;
                if (n >= 2 && uint8_t(s[n - 2]) == 0xc2 && uint8_t(s[n - 1]) == 0xa7) n -= 2;
                if (!n) {
                    complete = false;
                    return;
                }
            }
            if (ui) {
                const size_t nl = s.substr(0, n).find_first_of("\r\n");
                if (nl != Name::npos) {
                    line.add(s.substr(0, nl));
                    flush();
                    s.remove_prefix(nl + 1);
                    continue;
                }
            }
            line.add(s.substr(0, n));
            s.remove_prefix(n);
            if (!s.empty()) flush();
        }
    }
};
void text(Tag tag, Display& out, int depth = 0) {
    if (!out.complete || !tag.type) return;
    if (depth >= 24) {
        out.complete = false;
        return;
    }
    if (tag.type == 8) out.add(string(tag));
    if (tag.type == 9) {
        if (!list(tag, 512, [&](Tag item) {
                text(item, out, depth + 1);
                return out.complete;
            }))
            out.complete = false;
    }
    if (tag.type != 10) return;
    auto body = get(tag, "contents");
    if (body.type) {
        out.flush();
        text(body, out, depth + 1);
        return;
    }
    auto wrapped = get(tag, "");
    if (wrapped.type) {
        text(wrapped, out, depth + 1);
        return;
    }
    auto label = get(tag, "text");
    if (!label.type) label = get(tag, "fallback");
    if (!label.type) label = get(tag, "translate");
    out.add(string(label));
    auto with = get(tag, "with");
    if (with.type) {
        out.add(" ");
        text(with, out, depth + 1);
    }
    auto more = get(tag, "extra");
    if (more.type) text(more, out, depth + 1);
}
bool natural(Name token, unsigned& out) {
    if (token.empty() || token.size() > 10) return false;
    uint64_t v = 0;
    for (char c : token) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    if (v > 2147483647u) return false;
    out = unsigned(v);
    return true;
}
Name next(Name& input) {
    const auto k = input.find(' ');
    const auto result = input.substr(0, k);
    input.remove_prefix(k == input.npos ? input.size() : k + 1);
    return result;
}
bool numeric(Name s, float& value) {
    if (s.empty() || s.size() > 48 || s.find_first_not_of("0123456789+-.eE") != s.npos) return false;
    char str[49]{};
    std::memcpy(str, s.data(), s.size());
    char* end = nullptr;
    value = std::strtof(str, &end);
    return end == str + s.size() && std::isfinite(value);
}
} // namespace

bool Dialog::field(Tag item) {
    if (nfields_ == max_fields || type_of(item) != "number_range") return false;
    auto& f = fields_[nfields_];
    f = {};
    f.key = string(get(item, "key"));
    if (!key_valid(f.key, false)) return false;
    for (unsigned i = 0; i < nfields_; ++i)
        if (fields_[i].key == f.key) return false;
    if (!controls_only_) f.label = get(item, "label");
    if (!number(get(item, "start"), f.start) || !number(get(item, "end"), f.end)) return false;
    Tag initial = get(item, "initial"), step = get(item, "step");
    f.initial = f.start * 0.5f + f.end * 0.5f;
    if (initial.type && !number(initial, f.initial)) return false;
    if (step.type && (!number(step, f.step) || f.step <= 0)) return false;
    if (f.initial < std::min(f.start, f.end) || f.initial > std::max(f.start, f.end) ||
        std::max(std::abs(f.start), std::abs(f.end)) > 1e12f)
        return false;
    ++nfields_;
    return true;
}

bool Dialog::button(Tag item) {
    if (nbuttons_ == max_buttons || item.type != 10) return false;
    auto& b = buttons_[nbuttons_++];
    b = {};
    if (!controls_only_) b.label = get(item, "label");
    const Tag action = get(item, "action");
    if (!action.type) {
        b.kind = Kind::close;
        return true;
    }
    const auto name = type_of(action);
    b.dynamic = name.substr(0, 8) == "dynamic/";
    if (name == "custom" || name == "dynamic/custom") {
        b.value = string(get(action, "id"));
        b.payload = get(action, b.dynamic ? "additions" : "payload");
        if (!key_valid(b.value, true) || b.payload.body.n > 2048 ||
            (b.dynamic && b.payload.type && b.payload.type != 10))
            return true;
        // Ambiguous duplicate fields cannot safely be round-tripped.
        if (b.dynamic)
            for (unsigned i = 0; i < nfields_; ++i)
                if (get(b.payload, fields_[i].key).type) return true;
        b.kind = Kind::custom;
    } else if (!controls_only_ && play_ && (name == "run_command" || name == "dynamic/run_command")) {
        b.value = string(get(action, b.dynamic ? "template" : "command"));
        // A command must be displayed verbatim to obtain a user click. For
        // invisible, formatted or unrepresentable text disable this action.
        if (b.value.empty() || b.value.size() > 256 || b.value.back() == ' ') return true;
        for (auto c : b.value)
            if (c < ' ' || c > '~') return true;
        b.kind = Kind::command;
    }
    return true;
}
bool Dialog::load(Tag root) {
    if (root.type != 10) return false;
    Tag inputs = get(root, "inputs");
    if (inputs.type && !list(inputs, max_fields, [this](Tag tag) { return field(tag); })) return false;
    auto type = type_of(root);
    if (type == "notice") {
        auto one = get(root, "action");
        if (one.type) return button(one);
        buttons_[nbuttons_++] = {Tag{}, Tag{}, Name{}, Kind::close, false};
        return true;
    }
    if (type == "confirmation") return button(get(root, "yes")) && button(get(root, "no"));
    if (type == "multi_action") {
        if (!list(get(root, "actions"), max_buttons, [this](Tag tag) { return button(tag); }))
            return false;
        auto exit = get(root, "exit_action");
        if (exit.type && !button(exit)) return false;
        return nbuttons_ != 0;
    }
    return false;
}
void Dialog::present(Tag root, Events& ui) {
    char line[960];
    std::snprintf(line, sizeof(line), "open %u %u %u", serial_, nfields_, nbuttons_);
    ui.notice("DIALOG", line);
    Text t;
    Display single{t, nullptr};
    auto label = [&](Tag tag, Text& value) {
        value.length = 0;
        value.value[0] = 0;
        text(tag, single);
    };
    label(get(root, "title"), t);
    ui.notice("DIALOG_TITLE", t.length ? t.value : "服务器对话框");
    t.length = 0;
    t.value[0] = 0;
    Display body{t, &ui};
    text(get(root, "body"), body);
    body.flush();
    for (unsigned i = 0; i < nfields_; ++i) {
        const auto& f = fields_[i];
        label(f.label, t);
        std::snprintf(line, sizeof(line), "%u %.9g %.9g %.9g %.9g %s", i, double(f.start), double(f.end),
                      double(f.initial), double(f.step), t.value);
        ui.notice("DIALOG_RANGE", line);
    }
    for (unsigned i = 0; i < nbuttons_; ++i) {
        const auto& b = buttons_[i];
        label(b.label, t);
        const char* kind = b.kind == Kind::custom    ? "custom"
                           : b.kind == Kind::command ? "command"
                           : b.kind == Kind::close   ? "close"
                                                     : "disabled";
        std::snprintf(line, sizeof(line), "%u %s %s", i, kind,
                      t.length                ? t.value
                      : b.kind == Kind::close ? "关闭"
                                              : "操作");
        ui.notice("DIALOG_BUTTON", line);
        if (b.kind == Kind::command) {
            std::snprintf(line, sizeof(line), "%u %.*s", i, int(b.value.size()), b.value.data());
            ui.notice("DIALOG_COMMAND", line);
        }
    }
    if (!single.complete || !body.complete) {
        close(ui);
        ui.notice("DIALOG_NOTICE", "对话框文字超出显示上限，已停止交互。");
        return;
    }
    std::snprintf(line, sizeof(line), "ready %u", serial_);
    ui.notice("DIALOG", line);
}
bool Dialog::retain_entry_action() {
    if (nfields_ != 1 || nbuttons_ != 2) return false;
    auto& field = fields_[0];
    auto& action = buttons_[0];
    if (field.start != 0 || field.end != 100 || field.initial != 0 || field.step != 1 ||
        action.kind != Kind::custom || !action.dynamic || buttons_[1].kind != Kind::custom)
        return false;

    // Do not retain the incoming form. Only the protocol identifiers and
    // opaque additions needed by encode() must outlive this incoming packet.
    auto& payload = action.payload.body;
    if (!bytes_.alloc(field.key.size() + action.value.size() + payload.n)) return false;
    auto* out = bytes_.data;
    auto keep = [&](Name& name) {
        std::memcpy(out, name.data(), name.size());
        name = {reinterpret_cast<const char*>(out), name.size()};
        out += name.size();
    };
    keep(field.key);
    keep(action.value);
    if (payload.n) {
        std::memcpy(out, payload.p, payload.n);
        payload.p = out;
    }
    buttons_[1] = {};
    nbuttons_ = 1;
    return true;
}

bool Dialog::show(In in, bool play, Events& ui, bool controls_only) {
    close(ui);
    if (!in.p || in.n < 2 || in.n > 16384) return false;
    controls_only_ = controls_only;
    In r = in;
    if (!controls_only_) {
        if (!bytes_.alloc(in.n)) return false;
        std::memcpy(bytes_.data, in.p, in.n);
        r = {bytes_.data, bytes_.size};
    }
    play_ = play;
    uint8_t type;
    Tag root;
    if (!r.byte(type) || type != 10 || !read(r, type, root) || r.n || !load(root) ||
        (controls_only_ && !retain_entry_action())) {
        close(ui);
        return false;
    }
    serial_ = sequence.fetch_add(1) % 2147483647u + 1;
    if (controls_only_) {
        char handle[16];
        std::snprintf(handle, sizeof(handle), "%u", serial_);
        ui.notice("ENTRY_CONTROL", handle);
    } else {
        present(root, ui);
    }
    return true;
}
void Dialog::close(Events& ui) {
    if (serial_ && !controls_only_) ui.notice("DIALOG", "closed");
    serial_ = nfields_ = nbuttons_ = 0;
    bytes_.reset();
}

bool Dialog::encode(const Button& button, const float* values, Out<3072>& out) const {
    if (button.kind == Kind::command) {
        Name pattern = button.value;
        if (pattern.front() == '/') pattern.remove_prefix(1);
        char line[257]{};
        size_t length = 0;
        while (!pattern.empty()) {
            const size_t pos = button.dynamic ? pattern.find("$(") : Name::npos;
            const size_t take = std::min(pos, pattern.size());
            if (take > 256 - length) return false;
            std::memcpy(line + length, pattern.data(), take);
            length += take;
            if (pos == Name::npos) break;
            pattern.remove_prefix(pos + 2);
            const auto end = pattern.find(')');
            if (end == Name::npos) return false;
            unsigned i = 0;
            while (i < nfields_ && fields_[i].key != pattern.substr(0, end))
                ++i;
            if (i == nfields_) return false;
            const int n =
                std::snprintf(line + length, sizeof(line) - length,
                              std::trunc(values[i]) == values[i] ? "%.0f" : "%.9g", double(values[i]));
            if (n <= 0 || size_t(n) > 256 - length) return false;
            length += size_t(n);
            pattern.remove_prefix(end + 1);
        }
        if (!length || line[0] == '/' || line[0] == ' ') return false;
        out.string({line, length});
        return out.valid;
    }
    if (button.kind != Kind::custom) return false;
    out.string(button.value);
    const auto& extra = button.payload;
    // Protocol 774 frames an anonymous network tag with its VarInt byte
    // length. Even an absent tag occupies one byte (TAG_End). A boolean
    // presence flag would truncate the input seen by the Java decoder.
    if (!button.dynamic) {
        out.var(int32_t(1 + (extra.type ? extra.body.n : 0)));
        out.byte(extra.type);
        if (extra.type) out.append(extra.body.p, extra.body.n);
        return out.valid;
    }
    // One compound type and terminator, plus additions without their own
    // terminator. Every slider adds type + name length + name + TAG_Float.
    size_t length = 2 + (extra.type ? extra.body.n - 1 : 0);
    for (unsigned i = 0; i < nfields_; ++i)
        length += 7 + fields_[i].key.size();
    out.var(int32_t(length));
    const auto start = out.n;
    out.byte(10);
    if (extra.type) out.append(extra.body.p, extra.body.n - 1);
    for (unsigned i = 0; i < nfields_; ++i) {
        auto key = fields_[i].key;
        out.byte(5);
        out.byte(0);
        out.byte(uint8_t(key.size()));
        out.append(key.data(), key.size());
        uint32_t bits = 0;
        std::memcpy(&bits, values + i, sizeof(bits));
        for (int shift = 24; shift >= 0; shift -= 8)
            out.byte(uint8_t(bits >> shift));
    }
    out.byte(0);
    return out.valid && out.n - start == length;
}

Dialog::Result Dialog::choose(const Input& input, PlayReply reply, Events& ui) {
    const size_t size = strnlen(input.line, sizeof(input.line));
    if (!serial_ || !size || size == sizeof(input.line) || input.line[size - 1] == ' ')
        return Result::rejected;
    Name in(input.line, size);
    unsigned serial, index;
    if (!natural(next(in), serial) || serial != serial_ || !natural(next(in), index) ||
        index >= nbuttons_)
        return Result::rejected;
    const auto& b = buttons_[index];
    if (b.kind == Kind::disabled) return Result::rejected;
    float values[max_fields]{};
    for (unsigned i = 0; i < nfields_; ++i) {
        const auto& spec = fields_[i];
        float& value = values[i];
        if (!numeric(next(in), value) || value < std::min(spec.start, spec.end) ||
            value > std::max(spec.start, spec.end))
            return Result::rejected;
        if (spec.step > 0) {
            const double steps = (double(value) - spec.initial) / spec.step;
            if (std::abs(steps - std::round(steps)) > 0.0005) return Result::rejected;
        }
    }
    if (!in.empty()) return Result::rejected;
    if (b.kind != Kind::close) {
        Out<3072> msg(b.kind == Kind::command ? 6 : play_ ? 0x41 : 8);
        if (!reply.send || !encode(b, values, msg)) return Result::rejected;
        if (!msg.send(reply)) return Result::send_error;
    }
    close(ui);
    return Result::handled;
}
} // namespace mc::live
