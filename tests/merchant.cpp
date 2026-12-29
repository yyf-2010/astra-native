#include "inventory.hpp"
#include "item_preview.hpp"
#include "scene.hpp"
#include <bit>
#include <cassert>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace {
using Inv = mc::Inventory;
using Status = Inv::Status;
using Bytes = std::vector<uint8_t>;

void ingest(Inv& inv, const Bytes& packet, Status expected = Status::applied) {
    assert(inv.ingest(packet.data(), packet.size()));
    assert(inv.status() == expected);
}

void open(Inv& inv) {
    ingest(inv, {0x39, 7, 19, 8, 0, 1, 'X'});
    assert(inv.merchant() && !inv.offers() && inv.menu_size() == 3 && inv.slot_count() == 39);
}

struct Sink {
    std::vector<Bytes> packets;
    bool accept = true;
    mc::PlayReply reply() {
        return {this, [](void* context, const uint8_t* bytes, size_t n) {
            auto& s = *static_cast<Sink*>(context);
            s.packets.emplace_back(bytes, bytes + n);
            return s.accept;
        }};
    }
};

void fixed(Bytes& out, uint32_t bits) {
    for (int i = 3; i >= 0; --i) out.push_back(uint8_t(bits >> (8 * i)));
}

void terms(Bytes& out, bool locked = false, int uses = 2, int limit = 12,
           int special = -3, float multiplier = .25f, int demand = 3) {
    out.push_back(locked);
    fixed(out, uses);
    fixed(out, limit);
    fixed(out, 5); // trade XP
    fixed(out, special);
    fixed(out, std::bit_cast<uint32_t>(multiplier));
    fixed(out, demand);
}

// ItemCost (id, count, exact components), result Slot, optional second cost.
void simple(Bytes& p) {
    p.insert(p.end(), {1, 10, 0, 2, 1, 0, 0, 0});
}

void footer(Bytes& p) {
    p.insert(p.end(), {4, 0xac, 2, 1, 0}); // level 4, 300 XP, progress, no restock
}

Bytes sample() {
    Bytes p{0x32, 7, 2,
            0x83, 7, 10, 2, 1, 32, 9, 10, 8, 0, 9, 't','r','a','n','s','l','a','t','e',
            0, 4, 't','e','s','t', 0, // emerald, max stack 32, translated item name
            1, 0xdc, 9, 2, 1, 41, 1, 2, 3, 6, 8, 0, 2, 'X','Y', 4, // enchanted book
            1, 0x85, 8, 1, 1, 6, 8, 0, 3, 0xe4, 0xb9, 0xa6}; // second cost, book named 书
    terms(p);
    simple(p);
    terms(p, true);
    footer(p);
    return p;
}

void parse_and_select() {
    static_assert(Inv::handles(0x32));
    Inv inv;
    Sink sink;
    const auto p = sample();
    ingest(inv, p, Status::ignored);
    assert(!inv.merchant() && !inv.offers());
    open(inv);
    assert(!inv.select_trade(7, 0, 0, sink.reply()));
    ingest(inv, {0x14, 7, 9, 0, 0, 3, 1, 0, 0});
    ingest(inv, {0x14, 7, 9, 0, 3, 6, 1, 0, 0});
    ingest(inv, {0x5e, 4, 1, 0, 0});
    ingest(inv, p);
    const auto* m = inv.offers();
    assert(m && m->count == 2 && m->level == 4 && m->xp == 300);
    assert(m->revision && m->selected == -1 && m->show_progress && !m->can_restock);
    const auto& o = m->entries[0];
    assert(o.cost_a.id == 899 && o.base_count == 10 && o.cost_a.count == 14);
    assert(o.cost_a.max_stack == 32 && !std::strcmp(o.cost_a.name, "test"));
    assert(o.cost_b.id == 1029 && o.cost_b.count == 1 && !std::strcmp(o.cost_b.name, "书"));
    assert(o.result.id == 1244 && o.result.count == 1 && o.result.enchanted);
    assert(o.result.added == 2 && o.result.removed == 1 && !std::strcmp(o.result.name, "XY"));
    assert(o.uses == 2 && o.max_uses == 12 && o.remaining == 10 && o.xp == 5 && !o.locked);
    assert(o.demand == 3 && o.price_multiplier == .25f && o.special_price == -3);
    assert(m->entries[1].cost_b.empty() && m->entries[1].result.count == 2);
    assert(m->entries[1].locked && !m->entries[1].remaining);
    char name[32];
    Inv::item_name(o.cost_a.id, name, sizeof(name));
    assert(!std::strcmp(name, "emerald"));

    const uint32_t rev = m->revision;
    for (int i : {-1, 1, 2, INT32_MAX}) assert(!inv.select_trade(7, rev, i, sink.reply()));
    assert(!inv.select_trade(8, rev, 0, sink.reply()));
    assert(!inv.select_trade(7, rev - 1, 0, sink.reply()));
    assert(!inv.select_trade(7, rev, 0, {}));
    assert(sink.packets.empty());
    sink.accept = false;
    assert(!inv.select_trade(7, rev, 0, sink.reply()));
    assert(m->revision == rev && m->selected == -1);
    sink.accept = true;
    assert(inv.select_trade(7, rev, 0, sink.reply()));
    assert(m->revision != 0 && m->revision != rev && m->selected == 0);
    assert(!inv.select_trade(7, rev, 0, sink.reply()));
    assert(sink.packets == std::vector<Bytes>(2, Bytes{0x32, 0}));
    assert(inv.slot(0).count == 3 && inv.slot(1).empty() && inv.slot(2).empty());
    assert(inv.player(9).count == 6 && inv.cursor().count == 4 && inv.state_id() == 9);
    const auto selected_rev = m->revision;
    ingest(inv, p);
    assert(inv.offers()->selected == -1 && inv.offers()->revision != selected_rev);
    assert(!inv.select_trade(7, selected_rev, 0, sink.reply()));

    // If the transport delivers a new snapshot synchronously, the old send
    // must not set a selected index on the replacement.
    const mc::PlayReply refresh{&inv, [](void* ctx, const uint8_t* data, size_t n) {
        assert(n == 2 && data[0] == 0x32 && data[1] == 0);
        ingest(*static_cast<Inv*>(ctx), {0x32, 7, 0, 0, 0, 0, 1});
        return true;
    }};
    assert(inv.select_trade(7, inv.offers()->revision, 0, refresh));
    assert(!inv.offers()->count && inv.offers()->selected == -1);
}

void prices_and_limits() {
    Inv inv;
    open(inv);
    Bytes p{0x32, 7, 6};
    simple(p);
    terms(p, false, 0, 1, -12, .5f, -10); // no negative demand surcharge, price floor
    simple(p);
    terms(p, false, 1, 1, 1, .5f, -10);
    simple(p);
    terms(p, false, 3, 1, INT32_MAX, .5f, INT32_MAX);
    p.insert(p.end(), {1, 8, 1, 1, 12, 1, 1, 0, 0, 0}); // stack size override
    terms(p, false, 0, INT32_MAX, 0, .5f, 2);
    simple(p);
    terms(p, false, 0, 0, INT32_MIN, 0, INT32_MIN);
    simple(p);
    terms(p, false, 1, 2, 0, .1f, 1);
    footer(p);
    ingest(inv, p);
    const auto* m = inv.offers();
    assert(m && m->count == 6);
    const auto& a = m->entries;
    assert(a[0].cost_a.count == 1 && a[0].remaining == 1);
    assert(a[1].cost_a.count == 11 && a[1].locked && !a[1].remaining);
    assert(a[2].cost_a.count == 64 && a[2].locked && !a[2].remaining);
    assert(a[3].cost_a.count == 12 && a[3].remaining == INT32_MAX);
    assert(a[4].cost_a.count == 1 && a[4].locked && a[4].demand == INT32_MIN);
    assert(a[5].cost_a.count == 11 && !a[5].locked);

    // Both the window and the list length are VarInts, as is the outgoing index.
    ingest(inv, {0x39, 0xac, 2, 19, 8, 0, 0});
    p = {0x32, 0xac, 2, 0x80, 2};
    static_assert(Inv::max_offers == 256);
    for (int i = 0; i < Inv::max_offers; ++i) {
        simple(p);
        terms(p);
    }
    footer(p);
    ingest(inv, p);
    Sink sink;
    m = inv.offers();
    assert(m && m->count == 256 && inv.select_trade(300, m->revision, 255, sink.reply()));
    assert(m->selected == 255 && sink.packets.size() == 1);
    assert(sink.packets[0] == Bytes({0x32, 0xff, 1}));
    const auto retry = m->revision;
    sink.accept = false;
    assert(!inv.select_trade(300, retry, 1, sink.reply()));
    assert(m->selected == 255 && m->revision == retry);
    sink.accept = true;
    assert(inv.select_trade(300, retry, 1, sink.reply()));
    assert(m->selected == 1 && m->revision != retry);
    assert(!inv.select_trade(300, retry, 2, sink.reply()) && sink.packets.size() == 3);
    ingest(inv, {0x32, 0xac, 2, 0x81, 2}, Status::unsupported);
    assert(!inv.offers());
    ingest(inv, {0x32, 0xac, 2, 0, 0, 0, 0, 1});
    m = inv.offers();
    assert(m && !m->count && !m->show_progress && m->can_restock && m->selected == -1);
    assert(!inv.select_trade(300, m->revision, 0, sink.reply()));
}

void lifecycle() {
    Inv inv;
    Sink sink;
    const auto p = sample();
    open(inv);
    ingest(inv, p);
    const auto before = inv.offers()->revision;
    ingest(inv, {0x32, 6, 1}, Status::ignored);
    ingest(inv, {0x11, 6}, Status::ignored);
    assert(inv.offers()->revision == before);
    ingest(inv, {0x39, 8, 19, 8, 0, 0});
    ingest(inv, p, Status::ignored);
    assert(inv.merchant() && !inv.offers());
    open(inv);
    ingest(inv, p);
    assert(!inv.select_trade(7, before, 0, sink.reply()));
    ingest(inv, {0x39, 7, 10, 8, 0, 0}); // another three-slot menu
    ingest(inv, p, Status::ignored);
    assert(!inv.merchant() && !inv.offers());
    open(inv);
    ingest(inv, p);
    ingest(inv, {0x28, 8, 0, 0, 0, 0, 1});
    assert(!inv.merchant() && !inv.offers());
    open(inv);
    ingest(inv, p);
    ingest(inv, {0x11, 7});
    assert(!inv.menu_open() && !inv.offers());
    open(inv);
    ingest(inv, p);
    assert(sink.packets.empty() && inv.close(sink.reply()));
    assert(!inv.merchant() && !inv.offers() && sink.packets[0] == Bytes({0x12, 7}));
    for (bool reset : {false, true}) {
        open(inv);
        ingest(inv, p);
        const auto old = inv.offers()->revision;
        ingest(inv, {0x14, 7, 1, 0, 3, 6, 1, 0, 0});
        if (reset) inv.reset();
        else inv.clear_menu();
        assert(!inv.menu_open() && !inv.offers() && inv.player(9).empty() == reset);
        open(inv);
        ingest(inv, p);
        assert(!inv.select_trade(7, old, 0, sink.reply()));
        assert(!inv.select_trade(7, before, 0, sink.reply()));
    }
    assert(sink.packets.size() == 1);
}

void rejected_packets() {
    Inv inv;
    open(inv);
    Sink sink;
    const auto good = sample();
    const auto reject = [&](const Bytes& p, Status status = Status::malformed) {
        ingest(inv, good);
        const auto prev = inv.offers()->revision;
        const auto errors = inv.rejected();
        ingest(inv, p, status);
        assert(inv.merchant() && !inv.offers() && inv.rejected() == errors + 1);
        assert(!inv.select_trade(7, prev, 0, sink.reply()));
    };
    for (size_t i = 1; i < good.size(); ++i)
        reject(Bytes(good.begin(), good.begin() + i));
    auto p = good;
    p.push_back(0);
    reject(p);
    p = good;
    p.back() = 2;
    reject(p);
    p = good;
    p[6] = 105; // exceeds the 774 component registry
    reject(p, Status::unsupported);
    p = good;
    p[7] = 104; // unknown component with no independent length
    reject(p, Status::unsupported);
    assert(inv.unsupported_component() == 104);
    p = good;
    p[9] = 1; // duplicate component
    reject(p);
    reject({0x32, 7, 0xff, 0xff, 0xff, 0xff, 0xff});
    reject({0x39, 8, 19});
    reject({0x11, 7, 1});
    p = {0x32, 7, 1};
    simple(p);
    terms(p);
    footer(p);
    for (int i : {3, 4, 6, 7, 10, 11, 12, 16, 20}) {
        auto bad = p;
        bad[i] = i == 10 || i == 11 ? 2 : i >= 12 ? 0xff : 0;
        reject(bad);
    }
    for (const float f : {std::numeric_limits<float>::infinity(),
                          std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::max()}) {
        p = {0x32, 7, 1};
        simple(p);
        terms(p, false, 0, 1, 0, f);
        footer(p);
        reject(p);
    }
    assert(sink.packets.empty());
}

void quick_move_packets() {
    Inv inv;
    Sink sink;
    ingest(inv, {0x14, 0, 4, 0, 0, 4, 1, 0, 0}); // Player crafting output.
    ingest(inv, {0x14, 0, 5, 0, 1, 8, 2, 0, 0});
    ingest(inv, {0x5e, 3, 0x83, 7, 0, 0});
    for (int button : {-1, 2, 3, INT32_MAX}) {
        assert(!inv.click(0, button, sink.reply()));
        assert(!inv.quick_move(0, 0, button, sink.reply()));
    }
    for (int index : {-999, -1, 2, 46, INT32_MAX})
        assert(!inv.quick_move(0, index, 0, sink.reply()));
    assert(!inv.quick_move(1, 0, 0, sink.reply()) && !inv.quick_move(0, 0, 1, {}));
    assert(sink.packets.empty());
    assert(inv.quick_move(0, 0, 0, sink.reply()));
    // No changed slots, followed by the unchanged plain cursor's HashedSlot.
    assert(sink.packets == std::vector<Bytes>({{0x11, 0, 5, 0, 0, 0, 1, 0, 1, 0x83, 7, 3, 0, 0}}));
    assert(inv.cursor().id == 899 && inv.cursor().count == 3 && inv.state_id() == 5);
    assert(inv.player(0).count == 4 && inv.player(1).count == 8 && inv.player(9).empty());

    // Workbench, multi-byte window and state IDs. A player update must not
    // change the active menu state. An unhashable cursor stays intact locally.
    ingest(inv, {0x39, 0xac, 2, 12, 8, 0, 0});
    ingest(inv, {0x14, 0xac, 2, 1, 0, 0, 4, 1, 0, 0});
    ingest(inv, {0x14, 0xac, 2, 0x81, 2, 0, 1, 32, 2, 0, 0});
    ingest(inv, {0x14, 0, 7, 0, 45, 6, 1, 0, 0});
    ingest(inv, {0x5e, 2, 1, 1, 0, 6, 8, 0, 1, 'Y'});
    sink.accept = false;
    assert(!inv.quick_move(300, 0, 1, sink.reply()));
    sink.accept = true;
    assert(inv.quick_move(300, 0, 1, sink.reply()));
    const Bytes bench{0x11, 0xac, 2, 0x81, 2, 0, 0, 1, 1, 0, 0};
    assert(sink.packets.size() == 3 && sink.packets[1] == bench && sink.packets[2] == bench);
    assert(inv.state_id() == 257 && inv.slot(0).count == 4 && inv.slot(1).count == 32);
    assert(inv.cursor().count == 2 && inv.cursor().added == 1 && inv.cursor().name[0] == 'Y');
    ingest(inv, {0x14, 0xac, 2, 2, 0, 0, 0});
    assert(!inv.quick_move(300, 0, 0, sink.reply()));
    ingest(inv, {0x11, 0xac, 2});
    assert(!inv.quick_move(300, 0, 0, sink.reply())); // Overlaps a populated player slot.
    assert(inv.quick_move(0, 45, 1, sink.reply()));
    assert(sink.packets.size() == 4 && sink.packets.back() == Bytes({0x11, 0, 7, 0, 45, 1, 1, 0, 0}));

    // Double chest slot 89 aliases player slot 44. A synchronous server
    // response must win.
    ingest(inv, {0x39, 8, 5, 8, 0, 0});
    ingest(inv, {0x14, 8, 9, 0, 89, 5, 2, 0, 0});
    assert(inv.player(44).count == 5 && !inv.quick_move(8, 90, 0, sink.reply()));
    const mc::PlayReply refresh{&inv, [](void* ctx, const uint8_t* data, size_t n) {
        auto& inventory = *static_cast<Inv*>(ctx);
        assert(Bytes(data, data + n) == Bytes({0x11, 8, 9, 0, 89, 0, 1, 0, 0}));
        ingest(inventory, {0x14, 8, 10, 0, 89, 0});
        ingest(inventory, {0x5e, 4, 1, 0, 0});
        return true;
    }};
    assert(inv.quick_move(8, 89, 0, refresh));
    assert(inv.state_id() == 10 && inv.player(44).empty() && inv.cursor().count == 4);

    // Unknown menu type with three server-defined slots.
    ingest(inv, {0x39, 9, 99, 8, 0, 0});
    assert(!inv.quick_move(9, 2, 0, sink.reply()));
    ingest(inv, {0x12, 9, 12, 3, 0, 0, 1, 1, 0, 0, 0});
    assert(inv.quick_move(9, 2, 0, sink.reply()));
    assert(sink.packets.size() == 5 && sink.packets.back() == Bytes({0x11, 9, 12, 0, 2, 0, 1, 0, 0}));
    assert(inv.slot(2).count == 1 && !inv.quick_move(9, 3, 1, sink.reply()));
}

void quick_move_trades() {
    Inv inv;
    Sink sink;
    open(inv);
    ingest(inv, {0x14, 7, 3, 0, 0, 32, 0x83, 7, 0, 0});
    ingest(inv, {0x14, 7, 4, 0, 1, 3, 0x85, 8, 0, 0});
    assert(inv.quick_move(7, 0, 0, sink.reply()) && inv.quick_move(7, 1, 1, sink.reply()));
    assert(sink.packets == std::vector<Bytes>({{0x11, 7, 4, 0, 0, 0, 1, 0, 0},
                                               {0x11, 7, 4, 0, 1, 1, 1, 0, 0}}));
    ingest(inv, sample());
    assert(!inv.quick_move(7, 2, 0, sink.reply())); // A quote alone is not an output.
    ingest(inv, {0x14, 7, 5, 0, 2, 1, 0xdc, 9, 1, 0, 6, 8, 0, 1, 'X'});
    const auto* m = inv.offers();
    const auto rev = m->revision;
    assert(m->selected == -1 && inv.quick_move(7, 2, 0, sink.reply()));
    assert(m->revision == rev && m->selected == -1 && m->entries[0].uses == 2);
    assert(m->entries[0].remaining == 10 && inv.state_id() == 5 && inv.cursor().empty());
    assert(inv.slot(0).count == 32 && inv.slot(1).count == 3 && inv.slot(2).added == 1);
    assert(sink.packets.size() == 3 && sink.packets.back() == Bytes({0x11, 7, 5, 0, 2, 0, 1, 0, 0}));
    ingest(inv, {0x32, 7, 0, 0, 0, 0, 0});
    assert(!inv.quick_move(7, 2, 0, sink.reply()));
    Bytes sold_out{0x32, 7, 1};
    simple(sold_out);
    terms(sold_out, false, 12, 12);
    footer(sold_out);
    ingest(inv, sold_out);
    assert(!inv.quick_move(7, 2, 0, sink.reply()));
    ingest(inv, {0x32, 7, 1}, Status::malformed);
    assert(!inv.quick_move(7, 2, 0, sink.reply()) && sink.packets.size() == 3);
}

// Drive the public Scene input and receipt path with an in-memory world.
struct MenuInput final : mc::live::Runtime {
    mc::live::Actions next, result;
    int target = -1;
    uint32_t revision = 0;
    bool received = false;
    std::string receipt;
    void print(const char* kind, const char* text) override {
        if (!std::strcmp(kind, "ITEM_RESULT")) receipt = text;
    }
    void stats(const mc::live::Statistics&, size_t, size_t) override {}
    bool stop() override { return false; }
    void input(mc::live::Actions& a) override {
        a = next;
        next = {};
        receipt.clear();
        received = false;
    }
    void assist(mc::live::Actions& a, const Inv& inv, const mc::World&, const mc::live::View&, bool) override {
        revision = inv.offers() ? inv.offers()->revision : 0;
        if (target < 0) return;
        const auto b = mc::PreviewSlots::bounds(inv, target);
        a.mouse_x = b.x + b.w - 1;
        a.mouse_y = b.y + b.h - 1;
    }
    void action_result(const mc::live::Actions& a) override { result = a; received = true; }
};

void scene_clicks() {
    MenuInput input;
    Sink sink;
    auto scene = std::make_unique<mc::live::Scene>(input);
    assert(scene->init_headless());
    mc::live::Registry registry;
    mc::live::Out<96> dimension(7);
    dimension.string("minecraft:dimension_type");
    dimension.var(1);
    dimension.string("x");
    const uint8_t bounds[]{1, 10, 3, 0, 5, 'm','i','n','_','y', 255,255,255,240,
                           3, 0, 6, 'h','e','i','g','h','t', 0,0,0,32, 0};
    assert(dimension.append(bounds, sizeof(bounds)) && registry.accept(dimension.data, dimension.n));
    const auto receive = [&](const Bytes& p) {
        assert(scene->accept(p[0], p.data(), p.size(), registry, sink.reply()) == mc::PlayHandling::accepted);
    };
    receive({0x30, 0,0,0,1, 0,1,1,'x', 1,2,2, 0,0,0, 0,1,'x',
             0,0,0,0,0,0,0,0, 0,255, 0,0,0, 0,0,0});
    // One column, stone below zero and air above. Spawn at (8, 0, 8).
    Bytes column{0x2c, 0,0,0,0,0,0,0,0, 0,12, 16,0,0,1,0,0, 0,0,0,0,0,0};
    column.resize(column.size()+7);
    receive(column);
    Bytes position{0x46, 1, 0x40, 0x20};
    position.resize(62);
    position[18] = 0x40;
    position[19] = 0x20;
    receive(position);
    assert(scene->metrics().view.loaded);

    const auto tick = [&](int slot, int click, int window, uint32_t revision, const Bytes& expected = {}) {
        input.target = slot;
        input.next.click = click;
        input.next.trade_window = window;
        input.next.trade_revision = revision;
        sink.packets.clear();
        assert(scene->tick(sink.reply()) && input.received);
        // Allow only routine movement and the tick-end marker alongside the action.
        assert(!sink.packets.empty() && sink.packets.back() == Bytes{0x0c});
        sink.packets.pop_back();
        std::erase_if(sink.packets, [](const Bytes& p) { return p[0] >= 0x1d && p[0] <= 0x20; });
        const bool sent = !expected.empty() && expected[0] == 0x11;
        assert(input.result.click_sent == sent && input.result.click == click);
        if (sent) assert(input.result.clicked_slot == slot && input.result.clicked_item > 0);
        if (expected.empty()) assert(sink.packets.empty());
        else assert(sink.packets == std::vector<Bytes>{expected});
    };
    receive({0x39, 7, 19, 8, 0, 0});
    receive({0x14, 7, 1, 0, 0, 16, 1, 0, 0});
    receive({0x14, 7, 2, 0, 2, 1, 0xdc, 9, 0, 0});
    tick(2, 2, 7, 0); // Output needs a list, payment slots do not.
    tick(0, 3, 7, 0, {0x11, 7, 2, 0, 0, 1, 1, 0, 0});
    receive(sample());
    tick(2, -1, 0, 0); // Hover only.
    const auto rev = input.revision;
    assert(rev && input.result.clicked_slot == -1);
    tick(2, 4, 7, rev);
    tick(2, 2, 0, 0);
    tick(2, 2, 8, rev);
    tick(0, 2, 7, 0);
    input.next.receipt = 23;
    tick(2, 2, 7, rev, {0x11, 7, 2, 0, 2, 0, 1, 0, 0});
    assert(input.result.clicked_item == 1244 && input.receipt == "23 0 0 0 2 3 2 1244 1");
    receive(sample());
    input.next.receipt = 24;
    tick(2, 3, 7, rev); // Same window, replacement list.
    assert(input.receipt == "24 0 0 0 2 3 2 1244 0");
    const auto fresh = input.revision;
    assert(fresh != rev);
    receive({0x14, 7, 9, 0, 38, 6, 1, 0, 0});
    tick(38, 3, 7, fresh, {0x11, 7, 9, 0, 38, 1, 1, 0, 0});
    input.next.trade_index = 0;
    tick(2, 2, 7, fresh); // Never combine a selection and a click.
    input.next.trade_index = 0;
    tick(-1, -1, 7, fresh, {0x32, 0});
    tick(2, 2, 7, fresh);
    assert(input.revision != fresh);
    tick(2, 3, 7, input.revision, {0x11, 7, 9, 0, 2, 1, 1, 0, 0});
    receive({0x11, 7});
    tick(2, 3, 7, fresh);

    receive({0x39, 8, 10, 8, 0, 0}); // Non-merchant three-slot menu.
    receive({0x14, 8, 7, 0, 2, 1, 2, 0, 0});
    tick(2, 2, 7, fresh);
    tick(2, 2, 8, 0);
    tick(2, 2, 0, fresh);
    tick(2, 2, 0, 0, {0x11, 8, 7, 0, 2, 0, 1, 0, 0});
    tick(2, 0, 0, 0, {0x11, 8, 7, 0, 2, 0, 0, 0, 0});
    tick(2, 1, 0, 0, {0x11, 8, 7, 0, 2, 1, 0, 0, 0});
    input.next.menu = true;
    tick(2, 3, 0, 0, {0x12, 8});
    receive({0x14, 0, 6, 0, 0, 1, 2, 0, 0});
    input.next.menu = true;
    tick(0, 2, 0, 0); // Opening a bag cannot replay an old click.
    receive({0x11, 8}); // A delayed close must not hide the local bag.
    tick(0, 3, 0, 0, {0x11, 0, 6, 0, 0, 1, 1, 0, 0});
    receive({0x14, 0, 7, 0, 0, 0});
    tick(0, 3, 0, 0);
    input.next.mouse_x = ASTRA_FRAME_WIDTH;
    input.next.mouse_y = 0;
    tick(-1, 2, 0, 0);
}

void layout() {
    Inv inv;
    open(inv);
    constexpr int width = ASTRA_FRAME_WIDTH, height = ASTRA_FRAME_HEIGHT;
#if ASTRA_FRAME_WIDTH == 240
    constexpr int left[] = {20, 72, 146};
    constexpr int top = 43, w = 26, h = 18, pack = 110;
#else
    constexpr int left[] = {12, 47, 98};
    constexpr int top = 29, w = 18, h = 16, pack = 69;
#endif
    for (uint8_t i = 0; i < 3; ++i) {
        ingest(inv, {0x14, 7, 1, 0, i, uint8_t(i + 1), 1, 0, 0});
        const auto b = mc::PreviewSlots::bounds(inv, i);
        assert(b.x == left[i] && b.y == top && b.w == w && b.h == h);
    }
    // Every pixel above the pack, including the gaps, glyphs and outer edges.
    for (int y = 0; y < pack; ++y) {
        for (int x = 0; x < width; ++x) {
            int hit = -1;
            for (int i = 0; i < 3; ++i)
                if (x >= left[i] && x < left[i] + w && y >= top && y < top + h) hit = i;
            assert(inv.slot_at(x, y) == hit);
        }
    }
    for (int i = 3; i < 39; ++i) {
        const auto b = mc::PreviewSlots::bounds(inv, i);
        assert(b.y >= pack && inv.slot_at(b.x, b.y) == i);
        assert(inv.slot_at(b.x + b.w - 1, b.y + b.h - 1) == i);
    }
    std::vector<uint16_t> pixels(width * height);
    inv.render(pixels.data(), 2);
    const auto at = [&](int x, int y) { return pixels[y * width + x]; };
    const auto background = at(1, top);
    const int mid = top + h / 2;
    assert(at((left[0] + w + left[1]) / 2, mid) != background);
    assert(at((left[1] + w + left[2]) / 2, mid) != background);
    assert(at(left[2], top) != at(left[1], top));
#if ASTRA_FRAME_WIDTH == 240
    for (int y = 26; y <= 94; ++y)
        if (y <= 40 || y >= 64)
            for (int x = 6; x < 190; ++x) assert(at(x, y) == background);
    mc::PreviewSlots icons;
    inv.render(pixels.data(), -1, false, &icons);
    assert(icons.count == 3);
    for (int i = 0; i < 3; ++i) {
        const auto& icon = icons.slots[i];
        assert(icon.item == &inv.slot(i) && icon.x == left[i] && icon.y == top);
        assert(icon.w == w && icon.h == h);
    }
    icons.paint(pixels.data(), 1);
#endif
    ingest(inv, {0x39, 7, 10, 8, 0, 0});
    assert(!inv.merchant() && inv.slot_at(left[2], top) == -1);
    assert(inv.slot_at(width == 240 ? 6 : 3, width == 240 ? 13 : 8) == 0);
    inv.render(pixels.data());
    assert(at((left[1] + w + left[2]) / 2, mid) == background);
}

} // namespace

int main() {
    parse_and_select();
    prices_and_limits();
    lifecycle();
    rejected_packets();
    quick_move_packets();
    quick_move_trades();
    scene_clicks();
    layout();
}
