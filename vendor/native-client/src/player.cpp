#include "player.hpp"
#include "blocks.hpp"
#include "wire.hpp"
#include "world.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mc {
namespace {

constexpr double radians = 3.14159265358979323846 / 180.0;
constexpr double epsilon = 1e-7;
constexpr uint16_t unknown = 65535;
constexpr int max_step_height = 2;
constexpr int shape_units = 32;
enum Button : uint16_t {
    forward = 1, back = 2, left = 4, right = 8, jump = 16, sneak = 32,
    sprint = 64, attack = 128, use = 256, toggle_flight = 512, respawn = 1024, swap_hands = 2048,
    use_offhand = 4096, drop_item = 8192, drop_stack = 16384, pick_block = 32768
};

struct Reader {
    const uint8_t* p;
    size_t n;

    bool byte(uint8_t& b) {
        if (!n) return false;
        b = *p++;
        --n;
        return true;
    }
    bool var(int32_t& value) {
        VarInt v;
        uint8_t b;
        while (byte(b)) {
            const auto result = v.push(b);
            if (result == Result::invalid) return false;
            if (result == Result::ready) {
                value = v.value();
                return true;
            }
        }
        return false;
    }
    bool u32(uint32_t& value) {
        if (n < 4) return false;
        value = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
                (uint32_t(p[2]) << 8) | p[3];
        n -= 4;
        p += 4;
        return true;
    }
    bool real(float& f) {
        uint32_t bits;
        if (!u32(bits)) return false;
        std::memcpy(&f, &bits, sizeof(bits));
        return std::isfinite(f);
    }
    bool real(double& d) {
        uint32_t hi, lo;
        if (!u32(hi) || !u32(lo)) return false;
        const uint64_t bits = (uint64_t(hi) << 32) | lo;
        std::memcpy(&d, &bits, sizeof(bits));
        return std::isfinite(d);
    }

    // Protocol 774 LP Vec3: one zero byte, or two little-endian bytes
    // followed by a big-endian word and an optional VarInt scale extension.
    bool velocity(double& x, double& y, double& z) {
        uint8_t a, b;
        uint32_t high;
        if (!byte(a)) return false;
        if (!a) {
            x = y = z = 0;
            return true;
        }
        if (!byte(b) || !u32(high)) return false;
        const uint64_t bits = (uint64_t(high) << 16) | (uint64_t(b) << 8) | a;
        int32_t extension = 0;
        if ((a & 4) && (!var(extension) || extension == 0)) return false;
        const double scale = 4.0 * uint32_t(extension) + (a & 3);
        if (scale == 0) return false;
        const auto unpack = [=](int shift) {
            const int q = std::min(32766, int((bits >> shift) & 32767));
            return (q - 16383) * (scale / 16383.0);
        };
        x = unpack(3);
        y = unpack(18);
        z = unpack(33);
        return true;
    }

    bool attribute(int32_t& id, double& value) {
        int32_t count;
        if (!var(id) || id < 0 || id > 34 || !real(value) ||
            !var(count) || count < 0 || count > 128) return false;
        double added = 0, multiplier = 1;
        for (int i = 0; i < count; ++i) {
            int32_t len;
            if (!var(len) || len <= 0 || len > 1024 || size_t(len) > n) return false;
            // The local sprint input already supplies this modifier.
            constexpr char sprint_id[] = "minecraft:sprinting";
            const bool local = id == 22 && size_t(len) == sizeof(sprint_id) - 1 &&
                               std::memcmp(p, sprint_id, size_t(len)) == 0;
            p += len;
            n -= len;
            double amount;
            uint8_t op;
            if (!real(amount) || !byte(op) || op > 2) return false;
            if (local) continue;
            if (op == 0) value += amount;
            if (op == 1) added += amount;
            if (op == 2) multiplier *= 1 + amount;
        }
        value *= (1 + added) * multiplier;
        return std::isfinite(value);
    }
};

// The largest body here is Move Player Pos Rot (34 bytes). No heap or framing.
class Packet {
    uint8_t data_[40];
    size_t size_ = 0;
public:
    explicit Packet(uint8_t id) { byte(id); }
    Packet& byte(uint8_t b) {
        if (size_ < sizeof(data_)) data_[size_] = b;
        ++size_;
        return *this;
    }
    Packet& var(int32_t value) {
        uint8_t buf[5];
        const size_t count = encode(value, buf);
        for (size_t i = 0; i < count; ++i) byte(buf[i]);
        return *this;
    }
    Packet& be(uint64_t bits, int width) {
        while (width) byte(uint8_t(bits >> (8 * --width)));
        return *this;
    }
    Packet& real(double value) {
        uint64_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        return be(bits, 8);
    }
    Packet& real(float value) {
        uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        return be(bits, 4);
    }
    Packet& pos(int x, int y, int z) {
        return be(((uint64_t(x) & 0x3ffffff) << 38) |
                  ((uint64_t(z) & 0x3ffffff) << 12) | (uint64_t(y) & 0xfff), 8);
    }
    bool send(PlayReply reply) const {
        return size_ <= sizeof(data_) && reply.send && reply.send(reply.context, data_, size_);
    }
};

bool movement(PlayReply reply, bool pos, bool rot, double x, double y, double z,
              float yaw, float pitch, uint8_t flags) {
    Packet out(pos ? (rot ? 0x1e : 0x1d) : (rot ? 0x1f : 0x20));
    if (pos) out.real(x).real(y).real(z);
    if (rot) out.real(yaw).real(pitch);
    return out.byte(flags).send(reply);
}

bool valid_position(double x, double y, double z) {
    return std::abs(x) <= 3.2e7 && std::abs(z) <= 3.2e7 && std::abs(y) <= 2e7;
}

// Keep every sweep bounded even for a very large server-provided impulse.
double limit(double speed) { return std::clamp(speed, -8.0, 8.0); }

float bounded_yaw(double degrees) {
    // Preserve ordinary server angles exactly, including negative rotations.
    return float(std::abs(degrees) > 3600 ? std::fmod(degrees, 360.0) : degrees);
}

float bounded_pitch(double degrees) { return float(std::clamp(degrees, -90.0, 90.0)); }

}  // namespace

void Player::change_mode(int mode) {
    mode_ = (mode >= 0 && mode <= 3) ? mode : 3;
    can_fly_ = mode_ == 1 || mode_ == 3;
    instant_ = mode_ == 1;
    flying_ = mode_ == 3 || (can_fly_ && flying_);
    attr_.block_reach = mode_ == 1 ? 5 : 4.5;
    attr_.entity_reach = mode_ == 1 ? 5 : 3;
    dig_ = {};
    using_item_ = false;
    placement_ = {};
    mining_sound_ = {};
}

void Player::reset(int mode, int entity_id) {
    const auto picker = pick_entity_;
    const auto context = entities_;
    const auto inventory = inventory_;
    const auto lookup = item_at_;
    *this = Player{};
    inventory_ = inventory;
    item_at_ = lookup;
    set_entity_picker(context, picker);
    entity_id_ = entity_id;
    change_mode(mode);
}

bool Player::ingest(const uint8_t* packet, size_t n, PlayReply reply,ScaleUpdate* scale) {
    if (scale) *scale={};
    Reader r{packet, n};
    int32_t id, v;
    if (!packet || !r.var(id)) return false;
    switch (id) {
    case 0x04: // Block Changed Ack. We never predict block mutations locally.
        return r.var(v) && v >= 0 && !r.n;
    case 0x26: { // Game Event
        uint8_t reason;
        float value;
        if (!r.byte(reason) || reason > 13 || !r.real(value) || r.n) return false;
        if (reason == 3) {
            if (value < 0 || value > 3 || value != int(value)) return false;
            change_mode(int(value));
        }
        return true;
    }
    case 0x3e: {
        uint8_t flags;
        float fly, walk;
        if (!r.byte(flags) || flags > 15 || !r.real(fly) || !r.real(walk) || r.n ||
            fly < 0 || walk < 0) return false;
        flying_ = (flags & 2) || mode_ == 3;
        can_fly_ = flags & 4;
        instant_ = flags & 8;
        fly_speed_ = std::min(fly, 1.0f);
        attr_.speed = std::min(double(walk), 1.0);
        return true;
    }
    case 0x46: { // Player Position: resolve relative pose and delta independently.
        double px, py, pz, dx, dy, dz;
        float ry, rp;
        uint32_t f;
        if (!r.var(v) || v < 0 || !r.real(px) || !r.real(py) || !r.real(pz) ||
            !r.real(dx) || !r.real(dy) || !r.real(dz) || !r.real(ry) || !r.real(rp) ||
            !r.u32(f) || (f & ~511u) || r.n) return false;
        if (f & 1) px += x;
        if (f & 2) py += y;
        if (f & 4) pz += z;
        if (!valid_position(px, py, pz)) return false;
        ry = bounded_yaw(double(ry) + ((f & 8) ? yaw : 0));
        rp = bounded_pitch(double(rp) + ((f & 16) ? pitch : 0));
        double ax = vx_, ay = vy_, az = vz_;
        if (f & 256) {
            const double a = (pitch - rp) * radians, b = (yaw - ry) * radians;
            const double tz = az * std::cos(a) - ay * std::sin(a);
            ay = ay * std::cos(a) + az * std::sin(a);
            az = tz * std::cos(b) - ax * std::sin(b);
            ax = ax * std::cos(b) + tz * std::sin(b);
        }
        if (!Packet(0x00).var(v).send(reply) ||
            !movement(reply, true, true, px, py, pz, ry, rp, 0)) return false;
        x = sent_x_ = px;
        y = sent_y_ = py;
        z = sent_z_ = pz;
        yaw = sent_yaw_ = ry;
        pitch = sent_pitch_ = rp;
        vx_ = limit(dx + ((f & 32) ? ax : 0));
        vy_ = limit(dy + ((f & 64) ? ay : 0));
        vz_ = limit(dz + ((f & 128) ? az : 0));
        grounded = false;
        in_water_ = swimming_ = false;
        water_entry_speed_ = 0;
        positioned_ = true;
        idle_ticks_ = sent_flags_ = jump_delay_ = 0;
        placement_ = {};
        mining_sound_ = {};
        dig_ = {};
        using_item_ = false;
        return true;
    }
    case 0x47: {
        float ry, rp;
        uint8_t rel_y, rel_p;
        if (!r.real(ry) || !r.byte(rel_y) || rel_y > 1 ||
            !r.real(rp) || !r.byte(rel_p) || rel_p > 1 || r.n) return false;
        ry = bounded_yaw(double(ry) + (rel_y ? yaw : 0));
        rp = bounded_pitch(double(rp) + (rel_p ? pitch : 0));
        if (positioned_ && !movement(reply, false, true, x, y, z, ry, rp, sent_flags_))
            return false;
        yaw = sent_yaw_ = ry;
        pitch = sent_pitch_ = rp;
        return true;
    }
    case 0x63: {
        double dx, dy, dz;
        if (!r.var(v) || !r.velocity(dx, dy, dz) || r.n) return false;
        if (v == entity_id_) {
            vx_ = limit(dx);
            vy_ = limit(dy);
            vz_ = limit(dz);
        }
        return true;
    }
    case 0x66: {
        float health, saturation;
        if (!r.real(health) || !r.var(v) || v < 0 || !r.real(saturation) || r.n) return false;
        food_ = v;
        dead_ = health <= 0;
        if (dead_) {
            dig_ = {};
            using_item_ = false;
            vx_ = vy_ = vz_ = 0;
        }
        return true;
    }
    case 0x67:
        if (!r.var(v) || v < 0 || v > 8 || r.n) return false;
        if (v != slot) {
            dig_ = {};
            using_item_ = false;
            slot = v;
        }
        return true;
    case 0x81: { // Update Attributes
        int32_t count;
        if (!r.var(v) || !r.var(count) || count < 0 || count > 128) return false;
        auto next = attr_;
        ScaleUpdate visual;
        for (int i = 0; i < count; ++i) {
            int32_t key;
            double a;
            if (!r.attribute(key, a)) return false;
            switch (key) {
            case 5: next.mining = std::clamp(a, 0.0, 1024.0); break;
            case 6: next.block_reach = std::clamp(a, 0.0, 64.0); break;
            case 10: next.entity_reach = std::clamp(a, 0.0, 64.0); break;
            case 14: next.gravity = std::clamp(a, -1.0, 1.0); break;
            case 15: next.jump = std::clamp(a, 0.0, 8.0); break;
            case 20: next.efficiency = std::clamp(a, 0.0, 1024.0); break;
            case 22: next.speed = std::clamp(a, 0.0, 1.0); break;
            case 25: visual={v,float(std::clamp(a,1./16,16.))}; break;
            case 26: next.sneak = std::clamp(a, 0.0, 1.0); break;
            case 28: next.step = std::clamp(a, 0.0, double(max_step_height)); break;
            case 29: next.submerged = std::clamp(a, 0.0, 20.0); break;
            default: break;
            }
        }
        if (r.n) return false;
        if (v == entity_id_) attr_ = next;
        else if (scale) *scale=visual;
        return true;
    }
    default: return false;
    }
}

namespace {

enum Axis { X, Y, Z };
int cell(double v) { return int(std::floor(v)); }
double square(double v) { return v * v; }

struct Box {
    double lo[3], hi[3];
    void shift(int axis, double amount) {
        lo[axis] += amount;
        hi[axis] += amount;
    }
};

Box body(double x, double y, double z, double height) {
    // The Java peer widens float dimensions to double. Using literal .3
    // sends the player 1.19e-8 blocks into each wall at exact contact.
    constexpr double radius = double(.6f) * .5;
    return {{x - radius, y, z - radius},
            {x + radius, y + height, z + radius}};
}

Box shape(int x, int y, int z, const BlockBox& b) {
    return {{x + double(b.x0) / shape_units, y + double(b.y0) / shape_units,
             z + double(b.z0) / shape_units},
            {x + double(b.x1) / shape_units, y + double(b.y1) / shape_units,
             z + double(b.z1) / shape_units}};
}

constexpr BlockBox cube{0, 0, 0, 32, 32, 32};

struct CellBounds {
    int lo[3], hi[3];
};

CellBounds shape_cells(const Box& area) {
    // Include shapes that extend outside their cells, such as fence tops.
    return {{cell(area.lo[X] - .25), cell(area.lo[Y] - .5), cell(area.lo[Z] - .25)},
            {cell(area.hi[X] + .25), cell(area.hi[Y] + .25), cell(area.hi[Z] + .25)}};
}

bool loaded(const World& world, const Box& b) {
    for (int x = cell(b.lo[X] + epsilon); x <= cell(b.hi[X] - epsilon); ++x)
        for (int z = cell(b.lo[Z] + epsilon); z <= cell(b.hi[Z] - epsilon); ++z)
            for (int y = cell(b.lo[Y]); y <= cell(b.hi[Y] - epsilon); ++y)
                if (world.block(x, y, z) == unknown) return false;
    return true;
}

// Unloaded cells stop even a spectator, but cannot serve as ground for a jump.
double clip(const World& world, const Box& b, int axis, double delta,
            bool spectator = false, bool* known = nullptr) {
    if (!delta) return 0;
    Box area = b;
    if (delta < 0) area.lo[axis] += delta;
    else area.hi[axis] += delta;
    const auto cells = shape_cells(area);
    const int u = (axis + 1) % 3, v = (axis + 2) % 3;
    double result = delta;
    bool found = false;
    for (int x = cells.lo[X]; x <= cells.hi[X]; ++x) {
        for (int z = cells.lo[Z]; z <= cells.hi[Z]; ++z) {
            for (int y = cells.lo[Y]; y <= cells.hi[Y]; ++y) {
                const uint16_t state = world.block(x, y, z);
                if (state == 0 || (spectator && state != unknown)) continue;
                int count = 1;
                const BlockBox* boxes = state == unknown ? &cube : block_boxes(state, count);
                for (int i = 0; i < count; ++i) {
                    const Box s = shape(x, y, z, boxes[i]);
                    if (b.hi[u] <= s.lo[u] + epsilon || b.lo[u] >= s.hi[u] - epsilon ||
                        b.hi[v] <= s.lo[v] + epsilon || b.lo[v] >= s.hi[v] - epsilon) continue;
                    const double gap = delta > 0 ? s.lo[axis] - b.hi[axis] :
                                                   s.hi[axis] - b.lo[axis];
                    if (delta > 0 ? (gap < -epsilon || gap > result) :
                                    (gap > epsilon || gap < result)) continue;
                    const double clipped = delta > 0 ? std::max(0., gap) : std::min(0., gap);
                    if (known) found = (clipped == result && found) || state != unknown;
                    result = clipped;
                }
            }
        }
    }
    if (known) *known = found;
    return result;
}

enum class Fluid { none, water, lava };

Fluid fluid_kind(uint16_t state) {
    if (!liquid(state) && !waterlogged(state)) return Fluid::none;
    return block_visual(state).material == Material::Lava ? Fluid::lava : Fluid::water;
}

Fluid fluid_at(const World& w, int x, double sample, int z, bool deep = false) {
    const int y = cell(sample);
    const uint16_t state = w.block(x,y,z);
    const Fluid here = fluid_kind(state);
    if (here == Fluid::none) return here;
    const bool covered = fluid_kind(w.block(x,y+1,z)) == here;
    const int level = state >= 86 && state <= 93 ? state - 86 : 0;
    const double depth = covered ? 1.0 : (8-level)/9.0;
    if (sample >= y + depth) return Fluid::none;
    if (deep && here == Fluid::water && !covered && fluid_kind(w.block(x,y-1,z)) != here)
        return Fluid::none;
    return here;
}

Fluid fluid_at(const World& w, const Box& b, bool deep = false) {
    Fluid fluid = Fluid::none;
    for (int x = cell(b.lo[X]+epsilon); x <= cell(b.hi[X]-epsilon); ++x) {
        for (int z = cell(b.lo[Z]+epsilon); z <= cell(b.hi[Z]-epsilon); ++z) {
            const Fluid here = fluid_at(w,x,b.lo[Y]+epsilon,z,deep);
            if (here == Fluid::water) return here;
            if (here != Fluid::none) fluid = here;
        }
    }
    return fluid;
}

// The narrow axis of the collision box points at the backing wall.
// Positive gap means the body has not reached the exposed face yet.
struct LadderFace {
    int axis, sign;
    double gap;
};

bool ladder_face(const Box& b, int x, int z, uint16_t state, LadderFace& face) {
    if (!state) return false;
    const auto v = block_visual(state);
    if (v.material != Material::Ladder || !v.count) return false;
    const auto& box = v.boxes[0];
    const Box rung = shape(x,0,z,box);
    const int axis = box.x1 - box.x0 < shape_units ? X : Z;
    const bool positive = (axis == X ? box.x0 : box.z0) > 0;
    if (positive ? b.hi[axis] > rung.hi[axis] + epsilon :
                   b.lo[axis] < rung.lo[axis] - epsilon) return false;
    const double gap = positive ? rung.lo[axis] - b.hi[axis] : b.lo[axis] - rung.hi[axis];
    face = {axis, positive ? 1 : -1, gap};
    return true;
}

enum class Ladder { none, touching, pushing };

Ladder ladder_contact(const World& w, const Box& b, double input_x, double input_z) {
    const int feet = cell(b.lo[Y] + epsilon);
    const int head = cell(b.hi[Y] - epsilon);
    Ladder contact = Ladder::none;
    for (int x = cell(b.lo[X]+epsilon); x <= cell(b.hi[X]-epsilon); ++x) {
        for (int z = cell(b.lo[Z]+epsilon); z <= cell(b.hi[Z]-epsilon); ++z) {
            // A swimmer can reach the first rung while the feet are still in
            // the water cell, including the small gap above its surface.
            int y = feet;
            uint16_t state = w.block(x,y,z);
            while (y < head && liquid(state) && fluid_kind(state) == Fluid::water) {
                ++y;
                state = w.block(x,y,z);
            }
            LadderFace face;
            if (!ladder_face(b,x,z,state,face) || std::abs(face.gap) > epsilon) continue;
            const double input = face.axis == X ? input_x : input_z;
            if (face.sign * input > epsilon) return Ladder::pushing;
            contact = Ladder::touching;
        }
    }
    return contact;
}

bool supported(const World& w, Box b, double depth, double dx = 0, double dz = 0) {
    b.shift(X, dx);
    b.shift(Z, dz);
    bool ground = false;
    clip(w, b, Y, -depth, false, &ground);
    return ground;
}

void stay_on_edge(const World& w, const Box& b, double step, double& dx, double& dz) {
    const auto reduce = [](double d) { return std::abs(d) <= .05 ? 0. : d - std::copysign(.05, d); };
    const double depth = step + 1e-4;
    while (dx && !supported(w, b, depth, dx, 0)) dx = reduce(dx);
    while (dz && !supported(w, b, depth, 0, dz)) dz = reduce(dz);
    while (dx && dz && !supported(w, b, depth, dx, dz)) {
        dx = reduce(dx);
        dz = reduce(dz);
    }
}

struct Slide {
    Box box;
    double dx, dz;
    double distance2() const { return square(dx) + square(dz); }
};

Slide slide(const World& w, Box b, double dx, double dz, bool spectator) {
    const bool z_first = std::abs(dz) > std::abs(dx);
    if (z_first) {
        dz = clip(w, b, Z, dz, spectator);
        b.shift(Z, dz);
    }
    dx = clip(w, b, X, dx, spectator);
    b.shift(X, dx);
    if (!z_first) {
        dz = clip(w, b, Z, dz, spectator);
        b.shift(Z, dz);
    }
    return {b, dx, dz};
}

// A swimmer already flush with the wall can hit the underside of the
// first rung. Slide out along that edge only as fast as the inward push.
// Use the ordinary sweep so a block behind the player still stops motion.
Slide slide_under_ladder(const World& w, const Box& b, double dx, double dz) {
    const int y = cell(b.hi[Y]+epsilon);
    if (std::abs(b.hi[Y]-y) <= epsilon) {
        for (int x = cell(b.lo[X]+epsilon); x <= cell(b.hi[X]-epsilon); ++x) {
            for (int z = cell(b.lo[Z]+epsilon); z <= cell(b.hi[Z]-epsilon); ++z) {
                LadderFace face;
                if (!ladder_face(b,x,z,w.block(x,y,z),face) || face.gap >= -epsilon) continue;
                double& delta = face.axis == X ? dx : dz;
                if (face.sign * delta > epsilon)
                    delta = face.sign * std::max(face.gap, -std::min(.04,std::abs(delta)));
            }
        }
    }
    return slide(w,b,dx,dz,false);
}

Slide step_slide(const World& w, const Box& b, double dx, double dz, double max_step,
                 Slide blocked) {
    const double max_rise = clip(w, b, Y, max_step);
    const int first = cell((b.lo[Y] + epsilon) * shape_units) + 1;
    const int last = std::min(cell((b.lo[Y] + max_rise + epsilon) * shape_units),
                              first + max_step_height * shape_units - 1);
    if (last < first) return blocked;

    // Try surface heights in ascending order. Raising by the whole step
    // height can hit a ceiling beyond the start even when a shorter rise fits.
    bool heights[max_step_height * shape_units]{};
    const auto cells = shape_cells({{b.lo[X] + std::min(0., dx), b.lo[Y], b.lo[Z] + std::min(0., dz)},
                                    {b.hi[X] + std::max(0., dx), b.lo[Y] + max_rise,
                                     b.hi[Z] + std::max(0., dz)}});
    for (int x = cells.lo[X]; x <= cells.hi[X]; ++x) {
        for (int z = cells.lo[Z]; z <= cells.hi[Z]; ++z) {
            for (int y = cells.lo[Y]; y <= cells.hi[Y]; ++y) {
                const uint16_t state = w.block(x, y, z);
                if (!state || state == unknown) continue;
                int count;
                const BlockBox* boxes = block_boxes(state, count);
                for (int i = 0; i < count; ++i) {
                    const int top = y * shape_units + boxes[i].y1;
                    if (top >= first && top <= last) heights[top - first] = true;
                }
            }
        }
    }
    const double blocked_distance = blocked.distance2();
    for (int top = first; top <= last; ++top) {
        if (!heights[top - first]) continue;
        const double rise = std::min(double(top) / shape_units - b.lo[Y], max_rise);
        Box lifted = b;
        lifted.shift(Y, rise);
        auto path = slide(w, lifted, dx, dz, false);
        if (path.distance2() <= blocked_distance + 1e-12) continue;
        path.box.shift(Y, clip(w, path.box, Y, -rise));
        return path;
    }
    return blocked;
}

}  // namespace

bool Player::eyes_underwater(const World& w) const {
    return valid_position(x,y,z) && fluid_at(w,cell(x),eye_y(),cell(z)) == Fluid::water;
}

bool Player::send_motion(PlayReply reply, bool horizontal_collision) {
    const uint8_t flags = uint8_t(grounded | (horizontal_collision ? 2 : 0));
    ++idle_ticks_;
    const bool pos = square(x - sent_x_) + square(y - sent_y_) + square(z - sent_z_) >
                     square(.0002) || idle_ticks_ >= 20;
    const bool rot = yaw != sent_yaw_ || pitch != sent_pitch_;
    if (!pos && !rot && flags == sent_flags_) return true;
    if (!movement(reply, pos, rot, x, y, z, yaw, pitch, flags)) return false;
    if (pos) {
        sent_x_ = x;
        sent_y_ = y;
        sent_z_ = z;
        idle_ticks_ = 0;
    }
    sent_yaw_ = yaw;
    sent_pitch_ = pitch;
    sent_flags_ = flags;
    return true;
}

bool Player::move(const World& w, uint16_t keys, PlayReply reply) {
    const bool spectator = mode_ == 3;
    const bool duck = !flying_ && (keys & sneak);
    const int ahead = int(bool(keys & forward)) - int(bool(keys & back));
    const int strafe = int(bool(keys & left)) - int(bool(keys & right));
    Box b = body(x, y, z, height(pose_));
    const Fluid fluid = flying_ ? Fluid::none : fluid_at(w,b);
    const bool wet = fluid != Fluid::none;
    const double angle = yaw * radians;
    const double sn = std::sin(angle), cs = std::cos(angle);
    const Ladder ladder = flying_ ? Ladder::none :
        ladder_contact(w, b, strafe * cs - ahead * sn, ahead * cs + strafe * sn);
    const bool on_ladder = ladder != Ladder::none;
    const bool wants_run = (keys & sprint) && ahead > 0 && (!duck || swimming_) && (food_ > 6 || can_fly_);
    const bool swim = wants_run && !on_ladder && fluid == Fluid::water &&
                      fluid_at(w,b,true) == Fluid::water;
    const Pose desired = swim ? Pose::low : duck ? Pose::crouching : Pose::standing;
    const double rise = height(desired) - height(pose_);
    if (rise <= 0 || clip(w,b,Y,rise,spectator) >= rise-epsilon) {
        b.hi[Y] += rise;
        pose_ = desired;
    }
    swimming_ = swim;
    const bool floor = !flying_ && supported(w, b, .0001);
    const bool run = wants_run && (swim || pose_ == Pose::standing);
    if (run != sprinting_) {
        if (!Packet(0x29).var(entity_id_).var(run ? 1 : 2).var(0).send(reply)) return false;
        sprinting_ = run;
    }

    // Horizontal input is normalized before applying local acceleration.
    // Yaw 0 faces +Z; strafing right at that yaw decreases X.
    double acceleration = floor ? attr_.speed : .02;
    if (wet) acceleration = .02;
    if (run) acceleration *= 1.3;
    if (!swim && pose_ != Pose::standing) acceleration *= attr_.sneak;
    if (flying_) acceleration = fly_speed_ * (run ? 2.0 : 1.0);
    acceleration *= .98 * (strafe && ahead ? .7071067811865475 : 1.);
    if (std::abs(vx_) < .003) vx_ = 0;
    if (std::abs(vz_) < .003) vz_ = 0;
    if (std::abs(vy_) < .003) vy_ = 0;
    const double tilt = swim ? pitch * radians : 0;
    const double forward_input = ahead * std::cos(tilt);
    vx_ += (strafe * cs - forward_input * sn) * acceleration;
    vz_ += (forward_input * cs + strafe * sn) * acceleration;

    if (jump_delay_) --jump_delay_;
    if (!(keys & jump)) jump_delay_ = 0;
    const auto fall = [&](double speed) {
        return wet ? speed * .8 - .02 : (speed - attr_.gravity) * .98;
    };
    if (on_ladder) {
        vx_ = std::clamp(vx_, -.15, .15);
        vz_ = std::clamp(vz_, -.15, .15);
        // Use the rung impulse after the same drag and gravity as free motion.
        // Sneaking holds position even when the rung is waterlogged.
        if (duck) vy_ = 0;
        else if (ladder == Ladder::pushing || (keys & jump)) vy_ = fall(.2);
        else vy_ = std::max(vy_, -.15);
    } else if (flying_ || wet) {
        const int up = int(bool(keys & jump)) - int(bool(keys & sneak));
        vy_ += up * (flying_ ? fly_speed_ * 3. : .04);
        if (swim && !up) vy_ += (-std::sin(tilt)*.16 - vy_) * .22;
    } else if (floor && (keys & jump) && !jump_delay_ && attr_.jump > 0) {
        vy_ = std::max(vy_, attr_.jump);
        jump_delay_ = 10;
        if (run) {
            vx_ -= sn * .2;
            vz_ += cs * .2;
        }
    }

    double dx = limit(vx_), dz = limit(vz_);
    if (floor && !wet && duck && vy_ <= 0) stay_on_edge(w, b, attr_.step, dx, dz);
    const double dy = limit(vy_);
    const double actual_y = clip(w, b, Y, dy, spectator);
    const bool vertical_hit = actual_y != dy;
    b.shift(Y, actual_y);
    const bool rising_in_water = fluid == Fluid::water && !duck && !on_ladder &&
        (ahead || strafe) && ((keys & jump) || (swim && pitch < 0)) && dy > 0;
    auto path = rising_in_water && vertical_hit ?
        slide_under_ladder(w,b,dx,dz) : slide(w,b,dx,dz,spectator);
    if (!flying_ && attr_.step > 0 && (floor || (dy < 0 && vertical_hit)) && dy <= 0 &&
        (dx != path.dx || dz != path.dz)) {
        path = step_slide(w, b, dx, dz, attr_.step, path);
    }
    const bool hit_x = path.dx != dx, hit_z = path.dz != dz;
    if (hit_x || hit_z) {
        Box attempted = b;
        attempted.shift(X,dx);
        attempted.shift(Z,dz);
        terrain_wait = !loaded(w,attempted);
    }
    bool climb_from_water = false;
    if (wet && !on_ladder && !duck && (ahead || strafe) && (hit_x || hit_z)) {
        constexpr double lift = .6;
        Box raised = path.box;
        if (clip(w, raised, Y, lift) >= lift-epsilon) {
            raised.shift(Y, lift);
            const auto ledge = slide(w, raised, dx, dz, false);
            climb_from_water = ledge.distance2() >= square(dx)+square(dz)-epsilon &&
                               fluid_at(w, ledge.box) == Fluid::none && supported(w, ledge.box, lift+.025);
        }
    }
    x += path.dx;
    y = path.box.lo[Y];
    z += path.dz;
    if (!valid_position(x, y, z)) return false;
    if (flying_ && !spectator && vertical_hit && dy < 0 && supported(w, path.box, .0001)) {
        if (!Packet(0x27).byte(0).send(reply)) return false;
        flying_ = false;
    }
    grounded = !flying_ && dy <= 0 && supported(w, path.box, .0001);
    in_water_ = !flying_ && fluid_at(w,path.box) == Fluid::water;
    swimming_ &= in_water_;
    water_entry_speed_ = in_water_ && fluid != Fluid::water ?
        std::min(1.,.2*std::sqrt(.2*dx*dx+dy*dy+.2*dz*dz)) : 0;
    const double drag = flying_ ? .91 : swim ? .9 : wet ? .8 : floor ? .546 : .91;
    vx_ = hit_x ? 0 : path.dx * drag;
    vz_ = hit_z ? 0 : path.dz * drag;
    vy_ = vertical_hit ? 0 : dy;
    if (flying_) vy_ *= .6;
    else if (climb_from_water) vy_ = .30;
    else if (swim) vy_ = vy_ * .9 - .005;
    else vy_ = fall(vy_);
    return send_motion(reply, hit_x || hit_z);
}

namespace {

struct Ray {
    double origin[3], dir[3];

    bool intersects(const Box& b, double& near, uint8_t& face) const {
        constexpr uint8_t negative_face[3] = {4, 0, 2}; // west, down, north
        double far = 1e30;
        near = -1e30;
        for (int a = 0; a < 3; ++a) {
            if (std::abs(dir[a]) < 1e-12) {
                if (origin[a] < b.lo[a] || origin[a] > b.hi[a]) return false;
                continue;
            }
            double in = (b.lo[a] - origin[a]) / dir[a];
            double out = (b.hi[a] - origin[a]) / dir[a];
            if (in > out) std::swap(in, out);
            if (in > near) {
                near = in;
                face = negative_face[a] + (dir[a] < 0);
            }
            far = std::min(far, out);
            if (far < near || far <= 0) return false;
        }
        return true;
    }
};

struct Hit {
    int x = 0, y = 0, z = 0;
    uint16_t state = 0;
    uint8_t face = 0;
    bool inside = false;
    double distance = 0;
};

// Traverse only crossed cells, then test their component shapes. Do not turn
// an unloaded ray or a solid non-interactable barrier into a use-in-air click.
Hit trace(const World& w, const Ray& ray, double reach, bool collision_only = false) {
    int pos[3], step[3];
    double next[3], stride[3];
    for (int a = 0; a < 3; ++a) {
        pos[a] = cell(ray.origin[a]);
        step[a] = ray.dir[a] < 0 ? -1 : 1;
        if (std::abs(ray.dir[a]) < 1e-12) {
            next[a] = stride[a] = 1e30;
        } else {
            stride[a] = 1. / std::abs(ray.dir[a]);
            next[a] = (pos[a] + (step[a] > 0) - ray.origin[a]) / ray.dir[a];
        }
    }
    Hit hit;
    hit.distance = reach;
    double entry = 0;
    while (entry <= reach) {
        const int x = pos[X], y = pos[Y], z = pos[Z];
        const uint16_t state = w.block(x, y, z);
        if (state == unknown) return {x, y, z, unknown, 0, false, entry};
        if (state && (solid(state) || (!collision_only && targetable(state)))) {
            int count;
            const BlockBox* boxes = block_boxes(state, count);
            BlockBox selection = cube;
            if (!count) {
                // Non-colliding objects still have a narrow outline.
                const auto visual = block_visual(state);
                if (visual.material == Material::Torch) selection = torch_shape(visual.detail);
                if (visual.material == Material::Button) selection = button_shape(visual.detail);
                boxes = &selection;
                count = 1;
            }
            for (int i = 0; i < count; ++i) {
                double t;
                uint8_t face = 0;
                if (!ray.intersects(shape(x, y, z, boxes[i]), t, face)) continue;
                const double distance = std::max(entry, t);
                if (distance > hit.distance) continue;
                hit = {x, y, z, targetable(state) ? state : unknown, face, t < 0, distance};
            }
            if (hit.state) break;
        }
        entry = std::min(next[X], std::min(next[Y], next[Z]));
        for (int a = 0; a < 3; ++a) {
            if (next[a] <= entry + 1e-12) {
                pos[a] += step[a];
                next[a] += stride[a];
            }
        }
    }
    return hit;
}

Ray view_ray(double x, double y, double z, float yaw, float pitch) {
    const double a = yaw*radians, b = pitch*radians;
    return {{x,y,z},{-std::sin(a)*std::cos(b),-std::sin(b),std::cos(a)*std::cos(b)}};
}

// Derived from the supplied pc/1.21.11 blocks, materials and items tables.
// Each run ends at 'last' (inclusive). Hardness in twentieths is exact for
// these states. Pick0..3 require any, stone/copper, iron, diamond or better.
enum Tool : uint8_t {
    Hand, Axe, Shovel, Hoe, Pick, Pick0, Pick1, Pick2, Pick3,
    NeedShovel, Leaves, Wool, Web, Bamboo, Plant, Vine
};
struct MiningRule { uint16_t last; int16_t hardness20; Tool tool; };
constexpr MiningRule mining_rules[] = {
    {0, -20, Hand}, {7, 30, Pick0}, {9, 12, Shovel}, {13, 10, Shovel},
    {14, 40, Pick0}, {28, 40, Axe}, {84, 0, Hand}, {85, -20, Hand},
    {117, 2000, Hand}, {118, 10, Shovel}, {122, 5, Shovel}, {123, 10, Shovel},
    {124, 12, Shovel}, {128, 5, Shovel}, {129, 60, Pick2}, {130, 90, Pick2},
    {131, 60, Pick1}, {132, 90, Pick1}, {133, 60, Pick0}, {134, 90, Pick0},
    {135, 60, Pick0}, {162, 40, Axe}, {164, 14, Axe}, {167, 14, Shovel},
    {251, 40, Axe}, {559, 4, Leaves}, {561, 12, Hoe}, {562, 6, Hand},
    {563, 60, Pick1}, {564, 90, Pick1}, {565, 60, Pick1}, {577, 70, Pick0},
    {580, 16, Pick0}, {1730, 16, Axe}, {1986, 4, Hand}, {2034, 14, Pick},
    {2046, 30, Pick}, {2047, 80, Web}, {2056, 0, Hand}, {2092, 30, Pick},
    {2108, 16, Wool}, {2120, -20, Hand}, {2136, 0, Hand}, {2137, 60, Pick2},
    {2138, 100, Pick1}, {2139, 40, Pick0}, {2141, 0, Hand}, {2398, 30, Axe},
    {3166, 40, Axe}, {3167, 40, Pick0}, {3168, 1000, Pick3}, {3686, 0, Hand},
    {3687, 100, Pick0}, {3705, 200, Axe}, {3785, 40, Axe}, {3809, 50, Axe},
    {5105, 0, Hand}, {5106, 60, Pick2}, {5107, 90, Pick2}, {5108, 100, Pick2},
    {5109, 50, Axe}, {5117, 0, Hand}, {5125, 12, Shovel}, {5133, 70, Pick0},
    {5453, 20, Axe}, {5517, 60, Axe}, {5525, 8, Axe}, {5545, 14, Pick},
    {5625, 40, Pick0}, {6569, 20, Axe}, {6593, 10, Hand}, {6595, 10, Pick},
    {6659, 100, Pick}, {6679, 10, Axe}, {6681, 60, Pick2}, {6683, 90, Pick2},
    {6693, 0, Hand}, {6717, 10, Pick}, {6725, 2, NeedShovel}, {6726, 10, Pick},
    {6727, 4, NeedShovel}, {6743, 8, Hand}, {6744, 0, Hand}, {6745, 12, Shovel},
    {6761, 0, Hand}, {6795, 40, Axe}, {6796, 8, Pick0}, {6798, 10, Shovel},
    {6804, 25, Pick0}, {6814, 0, Hand}, {6815, 6, Hand}, {6817, -20, Hand},
    {6825, 20, Plant}, {6832, 10, Hand}, {6896, 0, Hand}, {6912, 6, Hand},
    {7552, 60, Axe}, {7556, 30, Pick0}, {7557, 20, Pick}, {7558, 30, Pick0},
    {7559, 15, Pick}, {7560, 20, Pick}, {7564, 15, Pick}, {7756, 4, Axe},
    {8098, 100, Pick0}, {8130, 6, Hand}, {8132, 20, Plant}, {8156, 0, Hand},
    {8316, 4, Vine}, {8444, 0, Hand}, {8476, 40, Axe}, {8556, 40, Pick0},
    {8716, 30, Pick0}, {8718, 12, Shovel}, {8720, 0, Hand}, {9132, 30, Pick0},
    {9245, 40, Pick0}, {9249, 0, Hand}, {9250, 100, Pick0}, {9258, 10, Pick},
    {9266, 40, Pick0}, {9275, -20, Hand}, {9276, 60, Pick0}, {9277, 60, Hand},
    {9279, 6, Hand}, {9291, 4, Plant}, {9371, 16, Pick0}, {9372, 60, Pick2},
    {9373, 90, Pick2}, {9381, 450, Pick}, {9525, 0, Hand}, {9526, 100, Pick2},
    {9766, 40, Axe}, {9778, -20, Hand}, {9779, 60, Hand}, {10427, 40, Pick0},
    {10472, 0, Hand}, {10712, 10, Axe}, {10992, 20, Hand}, {11004, 100, Pick0},
    {11028, 50, Axe}, {11060, 10, Pick}, {11076, 0, Hand}, {11108, 4, Axe},
    {11109, 100, Pick0}, {11120, 60, Pick0}, {11205, 16, Pick0}, {11229, 14, Pick},
    {11241, 70, Pick0}, {11257, 25, Pick0}, {11769, 6, Hand}, {12329, 40, Axe},
    {12330, 0, Hand}, {12364, -20, Hand}, {12428, 100, Pick0}, {12689, 30, Pick0},
    {12690, 6, Hand}, {12693, 10, Hoe}, {12709, 2, Hand}, {12710, 25, Pick0},
    {12711, 100, Pick0}, {12712, 10, Pick}, {12724, 0, Hand}, {13044, 20, Axe},
    {13127, 16, Pick0}, {13193, 40, Axe}, {13241, 40, Pick0}, {13247, 30, Pick0},
    {13281, 40, Pick0}, {13857, 40, Axe}, {14433, 60, Axe}, {14439, 0, Hand},
    {14509, 8, Plant}, {14593, 30, Pick0}, {14594, 60, Pick0}, {14612, 0, Hand},
    {14613, 13, Shovel}, {14638, -20, Hand}, {14642, 10, Hand}, {14643, 10, Pick0},
    {14644, 20, Hoe}, {14648, 40, Pick0}, {14649, 0, Hand}, {14661, 60, Pick0},
    {14763, 40, Pick}, {14827, 28, Pick0}, {14843, 36, Pick0}, {14859, 10, Shovel},
    {14886, 0, Hand}, {14887, 10, Hoe}, {14902, 10, Hand}, {14934, 0, Hand},
    {14944, 30, Pick0}, {15072, 0, Hand}, {15073, 56, Pick}, {15075, 60, Pick},
    {15088, 20, Bamboo}, {15089, 0, Hand}, {15091, -20, Hand}, {15093, 0, Hand},
    {15173, 30, Pick0}, {15253, 40, Pick0}, {15413, 30, Pick0}, {15493, 40, Pick0},
    {15573, 60, Pick0}, {15653, 30, Pick0}, {15813, 40, Pick0}, {15973, 30, Pick0},
    {16053, 40, Pick0}, {16219, 30, Pick0}, {16225, 40, Pick0}, {16237, 30, Pick0},
    {16243, 40, Pick0}, {16249, 60, Pick0}, {16261, 40, Pick0}, {16273, 30, Pick0},
    {16279, 40, Pick0}, {16291, 30, Pick0}, {16615, 40, Pick0}, {16939, 30, Pick0},
    {17263, 16, Pick0}, {18559, 30, Pick0}, {18883, 40, Pick0}, {19207, 30, Pick0},
    {19531, 40, Pick0}, {19855, 16, Pick0}, {20179, 60, Pick0}, {20503, 30, Pick0},
    {20535, 0, Hand}, {20551, 50, Axe}, {20567, 70, Pick0}, {20569, 50, Axe},
    {20581, 40, Pick0}, {20598, 50, Axe}, {20602, 70, Pick0}, {20634, 100, Pick},
    {20674, 70, Pick}, {20738, 40, Axe}, {20742, 0, Hand}, {20754, 40, Axe},
    {20755, 8, Pick0}, {20756, 0, Hand}, {20757, 20, Hoe}, {20759, 0, Hand},
    {20771, 40, Axe}, {20772, 8, Pick0}, {20773, 0, Hand}, {20774, 20, Hoe},
    {20829, 0, Hand}, {20843, 40, Axe}, {20847, 10, Axe}, {20911, 40, Axe},
    {21039, 60, Axe}, {21263, 40, Axe}, {21311, 10, Axe}, {21439, 60, Axe},
    {21519, 20, Axe}, {21540, -20, Hand}, {21549, 12, Axe}, {21565, 10, Hoe},
    {21589, 6, Axe}, {21613, 12, Axe}, {21614, 0, Hand}, {21615, 12, Hand},
    {21616, 1000, Pick3}, {21617, 600, Pick3}, {21623, 1000, Pick3}, {21627, 0, Hand},
    {21628, 70, Pick0}, {22033, 30, Pick0}, {22040, 40, Pick0}, {22043, 30, Pick0},
    {22049, 40, Pick0}, {22454, 30, Pick0}, {22540, 40, Pick0}, {22566, 10, Pick},
    {22892, 40, Pick0}, {22893, 16, Pick0}, {23165, 2, Hand}, {23199, 10, Hand},
    {23201, 30, Pick0}, {23249, 30, Pick}, {24484, 30, Pick0}, {24485, 15, Pick0},
    {24486, 6, Hand}, {24487, 5, Hand}, {24967, 30, Hoe}, {25096, 4, Hoe},
    {25106, 60, Hoe}, {25111, 60, Pick1}, {25112, 90, Pick1}, {25820, 60, Pick1},
    {26332, 60, Pick}, {27084, 60, Pick1}, {27340, 60, Pick}, {27532, 60, Pick1},
    {27552, 30, Pick}, {27553, 30, Pick0}, {27610, 0, Hand}, {27611, 2, Hoe},
    {27659, 0, Hand}, {27660, 2, Hoe}, {27700, 2, Plant}, {27718, 0, Hand},
    {27720, 10, Shovel}, {27723, 60, Pick0}, {29370, 70, Pick0}, {29373, 30, Pick},
    {29374, 25, Pick0}, {29376, 100, Pick1}, {29377, 100, Pick2}, {29379, 0, Hand},
    {29388, 6, Hand}, {29389, 0, Hand}, {29390, 1100, Hand}, {29406, 0, Hand},
    {29454, 30, Pick}, {29498, 1000, Hand}, {29500, 200, Pick}, {29663, 2, Hoe},
    {29670, 0, Hand},
};
constexpr size_t rule_count = sizeof(mining_rules) / sizeof(*mining_rules);
static_assert(mining_rules[rule_count - 1].last == 29670, "protocol 774 state range");

// Return required work in normal, grounded ticks. The server decides what
// actually breaks and when. In particular, an ack never changes the World.
double break_time(uint16_t state, int item, double efficiency) {
    const auto* r = std::lower_bound(mining_rules, mining_rules + rule_count, state,
        [](const MiningRule& rule, uint16_t s) { return rule.last < s; });
    if (r == mining_rules + rule_count || r->hardness20 <= 0) return -1;
    // Items 911..945: sword, shovel, pickaxe, axe, hoe in each tool tier.
    constexpr int speeds[] = {2, 5, 4, 12, 6, 8, 9};
    constexpr int levels[] = {0, 1, 1, 0, 2, 3, 4};
    const int tool = item >= 911 && item <= 945 ? item - 911 : -1;
    const int kind = tool % 5, tier = tool / 5;
    const bool shears = item == 1105;
    bool harvest = true;
    double speed = 1;
    switch (r->tool) {
    case Pick0: case Pick1: case Pick2: case Pick3:
        harvest = kind == 2 && levels[tier] >= r->tool - Pick0;
        [[fallthrough]];
    case Pick:
        if (kind == 2) speed = speeds[tier];
        break;
    case NeedShovel:
        harvest = kind == 1;
        [[fallthrough]];
    case Shovel:
        if (kind == 1) speed = speeds[tier];
        break;
    case Vine: case Plant: case Axe:
        if (kind == 3) speed = speeds[tier];
        if (kind == 0 && r->tool != Axe) speed = 1.5;
        if (shears && r->tool == Vine) speed = 2;
        break;
    case Leaves: case Hoe:
        if (kind == 4) speed = speeds[tier];
        if (r->tool == Leaves && (shears || kind == 0)) speed = shears ? 15 : 1.5;
        break;
    case Web:
        harvest = shears || kind == 0;
        if (harvest) speed = 15;
        break;
    case Wool:
        if (shears) speed = 5;
        break;
    case Bamboo:
        if (kind == 0) return 0;
        break;
    case Hand: break;
    }
    if (speed > 1) speed += efficiency;
    return (r->hardness20 / 20.) * (harvest ? 30 : 100) / speed;
}

bool swing(PlayReply reply, unsigned hand = 0) { return Packet(0x3c).var(hand).send(reply); }

}  // namespace

int32_t Player::next_sequence() {
    sequence_ = sequence_ == INT32_MAX ? 1 : sequence_ + 1;
    return sequence_;
}

uint8_t Player::mining_fill() const {
    if (!dig_.state || !(dig_.total > 0)) return 0;
    // Calculate once at simulation cadence, never in the rasterizer.
    return uint8_t(std::clamp(int(16 * (1 - dig_.remaining / dig_.total)), 1, 16));
}

bool Player::placed_at(int x, int y, int z) {
    if (!placement_.ticks || placement_.x != x || placement_.y != y || placement_.z != z)
        return false;
    placement_ = {};
    return true;
}

uint16_t Player::take_break_sound() {
    const auto state = break_sound_;
    break_sound_ = 0;
    return state;
}

bool Player::tracked_break(int& x, int& y, int& z) const {
    if (!mining_sound_.ticks || mining_sound_.played) return false;
    x = mining_sound_.x;
    y = mining_sound_.y;
    z = mining_sound_.z;
    return true;
}

int Player::break_feedback(int x, int y, int z) {
    auto& marker = mining_sound_;
    if (!marker.ticks || marker.x != x || marker.y != y || marker.z != z) return 0;
    if (marker.played) return 2;
    marker.played = true;
    return 1;
}

bool Player::dig_packet(PlayReply reply, uint8_t action) {
    if (!Packet(0x28).var(action).pos(dig_.x, dig_.y, dig_.z).byte(dig_.face)
            .var(next_sequence()).send(reply)) return false;
    if (action == 0 || action == 2) {
        // Local feedback at the completed action, as on the Java client.
        // The server remains authoritative for the actual terrain.
        const bool finished = action == 2 || mode_ == 1;
        mining_sound_ = {{dig_.x,dig_.y,dig_.z,20},finished};
        if (finished) {
            last_break_ = break_sound_ = dig_.state;
            attack_delay_ = 5;
        }
    } else if (action == 1)
        mining_sound_ = {};
    if (action != 0) dig_ = {};
    return true;
}

bool Player::interact(const World& w, uint16_t keys, uint16_t pressed, PlayReply reply, int only_air) {
    if (using_item_ && !(keys & using_item_)) {
        // RELEASE_USE_ITEM has no block prediction.
        if (!Packet(0x28).var(5).pos(0, 0, 0).byte(0).var(0).send(reply)) return false;
        using_item_ = false;
    }
    if (dig_.state && !(keys & attack) && !dig_packet(reply, 1)) return false;
    constexpr uint16_t use_keys = use | use_offhand;
    const bool repeat_use = (keys & use_keys) && !use_delay_;
    const bool repeat_attack = (keys & attack) && !attack_delay_;
    const bool pick = mode_ == 1 && (pressed & pick_block);
    if (mode_ == 3 || using_item_ || (!dig_.state && !pick && !(pressed & (attack | use_keys)) &&
                                    !repeat_use && !repeat_attack))
        return true;
    const unsigned hand = (pressed & use) ? 0 : (keys & use_offhand) != 0;

    const Ray ray = view_ray(x,eye_y(),z,yaw,pitch);
    const double reach = pick_entity_ ? std::max(attr_.block_reach, attr_.entity_reach) :
                                       attr_.block_reach;
    const Hit hit = trace(w, ray, reach);
    const double entity_reach = std::min(attr_.entity_reach, hit.distance);
    int entity = -1;
    if (pick_entity_ && entity_reach > epsilon) {
        entity = pick_entity_(entities_, x, eye_y(), z, ray.dir[X], ray.dir[Y], ray.dir[Z],
                              entity_reach);
        if (entity == entity_id_) entity = -1;
    }

    if (only_air && (hit.state || entity >= 0 || !inventory_ || item_at_(inventory_, slot) != only_air)) return true;
    const bool dig = keys & attack;
    const int item = dig && inventory_ ? item_at_(inventory_, slot) : 0;
    const bool block = hit.state && hit.state != unknown && hit.distance <= attr_.block_reach &&
                       hit.y >= -2048 && hit.y <= 2047;
    if (pick && entity < 0 && block)
        if (!Packet(0x23).pos(hit.x,hit.y,hit.z).byte(0).send(reply)) return false;
    if (dig_.state) {
        if (entity >= 0 || !block || dig_.state != hit.state || dig_.x != hit.x ||
            dig_.y != hit.y || dig_.z != hit.z || dig_.item != item) return dig_packet(reply, 1);
        double progress = attr_.mining * (grounded ? 1 : .2);
        if (liquid(w.block(cell(x), cell(eye_y()), cell(z)))) progress *= attr_.submerged;
        dig_.remaining -= progress;
        return dig_.remaining > 1e-8 || dig_packet(reply, 2);
    }
    if (dig && !(pressed & attack)) {
        if (!repeat_attack || !block || entity >= 0 ||
            (last_break_ == hit.state && mining_sound_.x == hit.x &&
             mining_sound_.y == hit.y && mining_sound_.z == hit.z)) return true;
    }
    if (!dig && !(pressed & use_keys) && !(repeat_use && block)) return true;
    if (!dig) use_delay_ = 4;
    if (entity >= 0) {
        Packet out(0x19);
        out.var(entity).var(dig ? 1 : 0);
        if (!dig) out.var(hand); // Attack has no hand field.
        return out.byte((keys & sneak) != 0).send(reply) && swing(reply, dig ? 0 : hand);
    }
    if (hit.state == unknown) return true;
    if (!block) {
        if (dig) return swing(reply);
        if (!Packet(0x40).var(hand).var(next_sequence()).real(yaw).real(pitch).send(reply))
            return false;
        using_item_ = hand ? use_offhand : use;
        return swing(reply, hand);
    }
    if (!dig) {
        const auto cursor = [&](int axis, int base) {
            return float(std::clamp((ray.origin[axis] - base) + hit.distance * ray.dir[axis],
                                    0., 1.));
        };
        if (!Packet(0x3f).var(hand).pos(hit.x, hit.y, hit.z).var(hit.face)
                  .real(cursor(X, hit.x)).real(cursor(Y, hit.y)).real(cursor(Z, hit.z))
                  .byte(hit.inside).byte(0).var(next_sequence()).send(reply)) return false;
        // Only play a local placement cue once a matching server update arrives.
        constexpr int dx[] = {0,0,0,0,-1,1};
        constexpr int dy[] = {-1,1,0,0,0,0};
        constexpr int dz[] = {0,0,-1,1,0,0};
        placement_ = {hit.x+dx[hit.face], hit.y+dy[hit.face], hit.z+dz[hit.face], 12};
        return swing(reply, hand);
    }
    if (mode_ == 2) return swing(reply); // No CanBreak component information.
    const double work = break_time(hit.state, item, attr_.efficiency);
    dig_ = {hit.x, hit.y, hit.z, hit.state, hit.face, work, work, item};
    if (!dig_packet(reply, 0) || !swing(reply)) return false;
    // Don't re-send a start on the same block while waiting for the update.
    if (instant_ || dig_.remaining < 0) {
        last_break_ = dig_.state;
        attack_delay_ = 5;
        dig_ = {};
        return true;
    }
    double progress = attr_.mining * (grounded ? 1 : .2);
    if (liquid(w.block(cell(x), cell(eye_y()), cell(z)))) progress *= attr_.submerged;
    dig_.remaining -= progress;
    if (dig_.remaining <= 1e-8) {
        last_break_ = dig_.state;
        attack_delay_ = 5;
        dig_ = {};
    }
    return true;
}

Player::Focus Player::focus(const World& w, EntityPicker inspect) const {
    const Ray ray = view_ray(x,eye_y(),z,yaw,pitch);
    const Hit hit = trace(w,ray,std::max(attr_.block_reach,attr_.entity_reach));
    const double reach = std::min(hit.distance,attr_.entity_reach);
    const int entity = inspect && entities_ && reach > epsilon ?
        inspect(entities_,x,eye_y(),z,ray.dir[X],ray.dir[Y],ray.dir[Z],reach) : -1;
    const uint16_t block = hit.state != unknown && hit.distance <= attr_.block_reach ? hit.state : 0;
    return {block, entity == entity_id_ ? -1 : entity};
}

double Player::camera_distance(const World& world, double x, double y, double z,
                               double dx, double dy, double dz) {
    double space = 4;
    for (const int axis : {X,Y,Z}) {
        for (double side : {-.11,.11}) {
            Ray ray{{x,y,z},{dx,dy,dz}};
            ray.origin[axis] += side;
            space = std::min(space,trace(world,ray,space,true).distance);
        }
    }
    return std::max(0.,space-.12);
}

void Player::turn(float& yaw, float& pitch, int dx, int dy) {
    yaw = bounded_yaw(double(yaw) + dx * .15);
    pitch = bounded_pitch(double(pitch) + dy * .15);
}

bool Player::tick(const World& w, const Controls& controls, PlayReply reply) {
    terrain_wait = false;
    water_entry_speed_ = 0;
    if (use_delay_) --use_delay_;
    if (attack_delay_) --attack_delay_;
    const uint16_t keys = controls.keys;
    if (mining_sound_.ticks && (!dig_.state || mining_sound_.played)) --mining_sound_.ticks;
    if (placement_.ticks) --placement_.ticks;
    const uint16_t pressed = keys & ~buttons_;
    buttons_ = keys;
    const bool select = controls.slot >= 0 && controls.slot <= 8 &&
                        controls.slot != requested_slot_ && controls.slot != slot;
    requested_slot_ = controls.slot;
    if (!positioned_) return true;
    if (dead_) {
        if ((pressed & respawn) && !Packet(0x0b).var(0).send(reply)) return false;
        return Packet(0x0c).send(reply);
    }
    if (!valid_position(x, y, z) || !std::isfinite(yaw) || !std::isfinite(pitch)) return false;
    turn(yaw, pitch, controls.dx, controls.dy);
    if (mode_ != 3 && (pressed & swap_hands)) {
        if (dig_.state && !dig_packet(reply, 1)) return false;
        if (!Packet(0x28).var(6).pos(0, 0, 0).byte(0).var(0).send(reply)) return false;
        using_item_ = 0;
    }
    if (mode_ != 3 && (pressed & (drop_item | drop_stack))) {
        const bool all = pressed & drop_stack;
        if (!Packet(0x28).var(all ? 3 : 4).pos(0,0,0).byte(0).var(0).send(reply))
            return false;
        dropped_ = int8_t(all ? -(slot+1) : slot+1);
    }
    if (!loaded(w, body(x, y, z, height(pose_)))) {
        // Never queue a click across chunk loading or eviction.
        dig_ = {};
        terrain_wait = true;
        return true;
    }
    const bool changing_tool = select && dig_.state;
    if (select) {
        if (dig_.state && !dig_packet(reply, 1)) return false;
        if (!Packet(0x34).be(uint16_t(controls.slot), 2).send(reply)) return false;
        slot = controls.slot;
        using_item_ = false;
    }
    if (can_fly_ && mode_ != 3 && (pressed & toggle_flight)) {
        if (!Packet(0x27).byte(flying_ ? 0 : 2).send(reply)) return false;
        flying_ = !flying_;
        vy_ = 0;
    }
    const uint8_t input = keys & 127;
    if (input != input_) {
        if (!Packet(0x2a).byte(input).send(reply)) return false;
        input_ = input;
    }
    return move(w, keys, reply) &&
           interact(w, changing_tool ? keys & ~attack : keys, pressed, reply, controls.only_air) &&
           Packet(0x0c).send(reply);
}

}  // namespace mc
