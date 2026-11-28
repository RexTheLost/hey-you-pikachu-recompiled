// The title screen's painted garden replaced by the game's real 3D Front Yard (docs/vr-plan.txt, "Yard title").
//
// The title frame draws a painting (stage 19) behind Pikachu. The painting shows the Front Yard's garden, which
// exists as a 3D level in the scene overlay at ROM 0x10F7F0. Each frame at the title this module:
//   1. puts the yard's data in the free upper half of RDRAM (once): the shared material block (ROM 0x4B4990,
//      raw, the game's segment 1) and the yard level block (ROM 0x65F670, LH5 + pointer fixups, segment 4),
//   2. writes a display list there that sets segments 1/4 to those copies, draws every yard piece
//      (yard_pieces.inc: piece list + model->world matrix, times the yard->title transform), restores the
//      title's segments and runs the command it replaced,
//   3. patches the title's display list: the first top-level G_DL to 0x0100C890 (start of Pikachu's object
//      drawing, after the painting and the camera) becomes a G_DL to that list.
// The game's own camera (baked into the title projection) then draws the yard; in VR both eyes get it in 3D.
#include "vr_yard.h"
#include "hyp_vr.h"
#include "hyp_trace.h"
#include "hyp_motion.h"

#include <librecomp/game.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {
    struct Piece { uint32_t dl; float m[16]; };
    const Piece pieces[] = {
#include "yard_pieces.inc"
    };

    // RDRAM layout of the injected data (the game leaves 0x400000-0x7FFFFF unused).
    constexpr uint32_t SEG1_ADDR = 0x600000;                 // shared materials, 0x50700 bytes
    constexpr uint32_t SEG4_ADDR = 0x660000;                 // yard level, 0x36B40 bytes
    constexpr uint32_t MTX_ADDR = 0x6A0000;                  // 64 bytes per piece
    constexpr uint32_t DL_ADDR = 0x6A8000;                   // injected display list
    constexpr uint32_t ROM_SEG1 = 0x4B4990, SEG1_SIZE = 0x50700;
    constexpr uint32_t ROM_LEVEL = 0x65F670, LEVEL_DMA_SIZE = 0x1AD28;

    std::mutex mutex;
    bool loaded = false, load_failed = false;
    std::vector<uint8_t> seg1, seg4;                          // big-endian bytes as in the ROM

    // ---- LH5 (the game's own decoder is func_80049F74; same algorithm as tools/lh5.py) ----
    struct Bits {
        const uint8_t* d; size_t len, pos = 0; uint64_t buf = 0; int n = 0;
        uint32_t peek(int k) { while (n < k) { buf = (buf << 8) | (pos < len ? d[pos] : 0); pos++; n += 8; } return (uint32_t)((buf >> (n - k)) & ((1u << k) - 1)); }
        uint32_t get(int k) { if (k == 0) return 0; uint32_t v = peek(k); n -= k; buf &= (n ? ((1ull << n) - 1) : 0); return v; }
    };
    struct Huff {
        int single = -1, maxlen = 0;
        int count[32] = {};
        std::vector<int> syms;                                // sorted by (length, symbol)
        void build(const std::vector<int>& lens) {
            single = -1; maxlen = 0; syms.clear(); std::memset(count, 0, sizeof(count));
            for (int l : lens) if (l > maxlen) maxlen = l;
            for (int L = 1; L <= maxlen; L++)
                for (size_t s = 0; s < lens.size(); s++) if (lens[s] == L) { syms.push_back((int)s); count[L]++; }
        }
        int decode(Bits& b) const {
            if (single >= 0) return single;
            int code = 0, first = 0, index = 0;
            for (int L = 1; L <= maxlen; L++) {
                code |= (int)b.get(1);
                if (code - first < count[L]) return syms[index + code - first];
                index += count[L]; first += count[L];
                first <<= 1; code <<= 1;
            }
            return -1;
        }
    };
    constexpr int NC = 510, NP = 14, NT = 19;
    bool read_pt(Bits& b, Huff& h, int nn, int nbit, int special) {
        int n = (int)b.get(nbit);
        if (n == 0) { h.build({}); h.single = (int)b.get(nbit); return true; }
        std::vector<int> lens(nn, 0);
        int i = 0;
        while (i < n && i < nn) {
            int c = (int)b.peek(3);
            b.get(3);
            if (c == 7) while (b.get(1) == 1) c++;
            lens[i++] = c;
            if (i == special) { int k = (int)b.get(2); while (k-- > 0 && i < nn) lens[i++] = 0; }
        }
        h.build(lens);
        return true;
    }
    bool read_c(Bits& b, Huff& h, const Huff& pt) {
        int n = (int)b.get(9);
        if (n == 0) { h.build({}); h.single = (int)b.get(9); return true; }
        std::vector<int> lens(NC, 0);
        int i = 0;
        while (i < n && i < NC) {
            int c = pt.decode(b);
            if (c < 0) return false;
            if (c <= 2) {
                c = c == 0 ? 1 : c == 1 ? (int)b.get(4) + 3 : (int)b.get(9) + 20;
                while (c-- > 0 && i < NC) lens[i++] = 0;
            } else {
                lens[i++] = c - 2;
            }
        }
        h.build(lens);
        return true;
    }
    bool lh5_decompress(const uint8_t* data, size_t len, size_t size, std::vector<uint8_t>& out) {
        Bits b{ data, len };
        Huff pt, ct, pp;
        out.clear(); out.reserve(size);
        uint32_t remaining = 0;
        while (out.size() < size) {
            if (remaining == 0) {
                remaining = b.get(16);
                if (!read_pt(b, pt, NT, 5, 3) || !read_c(b, ct, pt) || !read_pt(b, pp, NP, 4, -1)) return false;
            }
            remaining--;
            int c = ct.decode(b);
            if (c < 0) return false;
            if (c < 256) { out.push_back((uint8_t)c); continue; }
            int length = c - 256 + 3;
            int j = pp.decode(b);
            if (j < 0) return false;
            uint32_t dist = j <= 1 ? (uint32_t)j : (1u << (j - 1)) + b.get(j - 1);
            if (dist + 1 > out.size()) return false;
            size_t start = out.size() - dist - 1;
            for (int k = 0; k < length; k++) out.push_back(out[start + k]);
        }
        out.resize(size);
        return true;
    }

    uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

    bool load_from_rom() {
        std::span<const uint8_t> rom = recomp::get_rom();
        if (rom.size() < ROM_LEVEL + LEVEL_DMA_SIZE || be32(rom.data()) != 0x80371240) return false;
        seg1.assign(rom.data() + ROM_SEG1, rom.data() + ROM_SEG1 + SEG1_SIZE);
        const uint8_t* blob = rom.data() + ROM_LEVEL;
        const uint32_t packed = be32(blob), size = be32(blob + 4);
        if (packed + 8 > LEVEL_DMA_SIZE || size > 0x40000) return false;
        if (!lh5_decompress(blob + 8, packed, size, seg4)) return false;
        // Pointer fixups follow the packed data (16-byte aligned): {u32 offset, u32 segmented value}.
        for (uint32_t f = (8 + packed + 15) & ~15u; f + 8 <= LEVEL_DMA_SIZE; f += 8) {
            const uint32_t off = be32(blob + f), val = be32(blob + f + 4);
            if (off + 4 > seg4.size()) return false;
            seg4[off] = uint8_t(val >> 24); seg4[off + 1] = uint8_t(val >> 16); seg4[off + 2] = uint8_t(val >> 8); seg4[off + 3] = uint8_t(val);
        }
        return true;
    }

    // RDRAM keeps 32-bit words in host order.
    inline uint32_t rd(const uint8_t* rdram, uint32_t a) { return *reinterpret_cast<const uint32_t*>(rdram + (a & 0x7FFFFC)); }
    inline void wr(uint8_t* rdram, uint32_t a, uint32_t v) { *reinterpret_cast<uint32_t*>(rdram + (a & 0x7FFFFC)) = v; }
    void copy_block(uint8_t* rdram, uint32_t addr, const std::vector<uint8_t>& bytes) {
        for (size_t i = 0; i + 4 <= bytes.size(); i += 4) wr(rdram, addr + (uint32_t)i, be32(bytes.data() + i));
    }

    // Yard -> title world transform (row vectors): p_title = R((p_yard - off) / k - cam) + cam, R = yaw about +Y.
    struct Xform { float off[3]; float yaw_deg; float k; };
    Xform transform() {
        // HYP_YARD_T="dx dy dz yaw k" overrides (tuning); default from the painting fit.
        static Xform x = [] {
            Xform t{ { 70.0f, 18.431f, 165.0f }, 0.0f, 1.0f };
            if (const char* e = std::getenv("HYP_YARD_T")) {
                std::sscanf(e, "%f %f %f %f %f", &t.off[0], &t.off[1], &t.off[2], &t.yaw_deg, &t.k);
            }
            return t;
        }();
        return x;
    }

    void mat_mul(const float a[16], const float b[16], float o[16]) {
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++) {
                float s = 0;
                for (int k = 0; k < 4; k++) s += a[i * 4 + k] * b[k * 4 + j];
                o[i * 4 + j] = s;
            }
    }

    // N64 G_MTX: 16 s15.16 values; integer halves first (32 bytes), then fractions.
    void write_mtx(uint8_t* rdram, uint32_t addr, const float m[16]) {
        int32_t fx[16];
        for (int i = 0; i < 16; i++) fx[i] = (int32_t)std::lround((double)m[i] * 65536.0);
        for (int i = 0; i < 8; i++) {
            const uint32_t a = (uint32_t)fx[i * 2], b = (uint32_t)fx[i * 2 + 1];
            wr(rdram, addr + i * 4, (a & 0xFFFF0000u) | (b >> 16));
            wr(rdram, addr + 32 + i * 4, (a << 16) | (b & 0xFFFFu));
        }
    }

    std::atomic<bool> enabled_flag{ false };

    // ---- items: food, balls and vegetables to grab, carry and throw (VR title) ----
    enum class Kind { Food, Ball, Veg };
    struct ItemType { uint32_t dl; const char* name; Kind kind; float centre[3]; float radius; float half_y; };
    const ItemType item_types[] = {
#include "yard_items.inc"
    };
    constexpr int ITEM_TYPES = (int)(sizeof(item_types) / sizeof(item_types[0]));
    constexpr uint32_t ITEM_MTX_ADDR = MTX_ADDR + 0x4000;      // after the pieces' matrices (189 x 64 bytes)

    struct Item {
        int type;
        float pos[3];        // model origin, title world
        float vel[3] = {};
        float rot[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };    // model -> world rotation (row-vector 3x3)
        float spin[3] = {};  // angular velocity (rad/s, world axes)
        int held = -1;       // hand holding it
        bool touched = false;  // the player has picked it up or thrown it: Pikachu may go for it
        float grab_off[3] = {};
    };
    std::vector<Item> items;
    std::chrono::steady_clock::time_point last_step;
    bool stepped = false;

    std::mutex hand_mutex;
    hyp::vr_yard::Hand hands_now[2];
    float hands_upm = 12.0f;
    struct HandHist { float pos[3]; double t; };
    std::vector<HandHist> hand_hist[2];
    bool grab_was[2] = {};

    std::mutex toss_mutex;
    struct Toss { int item; float v[3]; };
    std::vector<Toss> tosses;

    // Yard walls in title coordinates (yard - (70, 18.431, 165)): fence box and the house footprint.
    constexpr float YARD_X0 = 3.0f, YARD_X1 = 150.0f, YARD_Z0 = -71.0f, YARD_Z1 = 84.0f;
    constexpr float HOUSE_X0 = 37.0f, HOUSE_X1 = 136.0f, HOUSE_Z1 = 31.0f;

    void spawn_items() {
        // In an arc in front of the standing spot (title camera ground point, looking +X), within reach.
        static const int order[] = { 0, 1, 2, 5, 6, 3, 7, 4, 8, 9, 10, 11 };
        const float* o = hyp::vr_yard::STAND_ORIGIN;
        for (int n = 0; n < ITEM_TYPES; n++) {
            const int t = order[n % 12] % ITEM_TYPES;
            const float a = -0.9f + 1.8f * (float)n / (float)(ITEM_TYPES - 1);       // -52..52 degrees
            const float dist = (n % 2) ? 9.0f : 6.5f;                                 // ~0.55 / 0.75 m
            Item it;
            it.type = t;
            it.pos[0] = o[0] + std::cos(a) * dist;
            it.pos[2] = o[2] + std::sin(a) * dist;
            it.pos[1] = hyp::vr_yard::GROUND_Y + item_types[t].half_y - item_types[t].centre[1];
            items.push_back(it);
        }
    }

    void rot_axis(float r[9], const float axis[3], float angle) {       // r = r * R(axis, angle) (row vectors)
        const float len = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
        if (len < 1e-6f || std::fabs(angle) < 1e-7f) return;
        const float x = axis[0] / len, y = axis[1] / len, z = axis[2] / len, c = std::cos(angle), s = std::sin(angle), k = 1 - c;
        // column-vector rotation matrix; for row vectors use its transpose
        const float R[9] = { c + x * x * k, x * y * k - z * s, x * z * k + y * s,
                             y * x * k + z * s, c + y * y * k, y * z * k - x * s,
                             z * x * k - y * s, z * y * k + x * s, c + z * z * k };
        float o[9];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) o[i * 3 + j] = r[i * 3 + 0] * R[j * 3 + 0] + r[i * 3 + 1] * R[j * 3 + 1] + r[i * 3 + 2] * R[j * 3 + 2];
        // re-orthonormalise rows (drift)
        for (int i = 0; i < 3; i++) {
            float* v = o + i * 3;
            for (int p = 0; p < i; p++) {
                const float* u = o + p * 3; const float d = v[0] * u[0] + v[1] * u[1] + v[2] * u[2];
                v[0] -= d * u[0]; v[1] -= d * u[1]; v[2] -= d * u[2];
            }
            const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (l > 1e-6f) { v[0] /= l; v[1] /= l; v[2] /= l; }
        }
        std::memcpy(r, o, sizeof(o));
    }

    void step_items(double now) {
        hyp::vr_yard::Hand hands[2];
        float upm;
        {
            std::lock_guard l{ hand_mutex };
            hands[0] = hands_now[0]; hands[1] = hands_now[1]; upm = hands_upm;
        }
        const auto tnow = std::chrono::steady_clock::now();
        float dt = stepped ? std::chrono::duration<float>(tnow - last_step).count() : 0.0f;
        last_step = tnow; stepped = true;
        if (dt > 0.05f) dt = 0.05f;
        const float g = 9.8f * upm;

        {   // debug tosses (HYP_CONTROL "yardtoss <item> vx vy vz", m/s): from 0.5 m in front of the eyes
            std::lock_guard l{ toss_mutex };
            for (const Toss& t : tosses) {
                if (t.item < 0 || t.item >= (int)items.size() || items[t.item].type < 0) continue;
                Item& it = items[t.item];
                it.held = -1;
                const float* o = hyp::vr_yard::STAND_ORIGIN;
                it.pos[0] = o[0] + 0.5f * upm; it.pos[1] = hyp::vr_yard::GROUND_Y + 1.3f * upm; it.pos[2] = o[2];
                for (int k = 0; k < 3; k++) it.vel[k] = t.v[k] * upm;
                it.spin[0] = 3.0f; it.spin[2] = -5.0f;
                it.touched = true;
            }
            tosses.clear();
        }

        for (int h = 0; h < 2; h++) {
            // hand velocity from the last ~0.1 s
            auto& hist = hand_hist[h];
            if (hands[h].valid) {
                hist.push_back({ { hands[h].pos[0], hands[h].pos[1], hands[h].pos[2] }, now });
                while (hist.size() > 2 && now - hist.front().t > 0.1) hist.erase(hist.begin());
            } else {
                hist.clear();
            }
            const bool grab = hands[h].valid && hands[h].grab;
            if (grab && !grab_was[h]) {                         // pick up the nearest item in reach
                int best = -1; float bestd = 1e9f;
                for (int i = 0; i < (int)items.size(); i++) {
                    if (items[i].held >= 0 || items[i].type < 0) continue;
                    const ItemType& ty = item_types[items[i].type];
                    float d2 = 0;
                    for (int k = 0; k < 3; k++) { const float d = items[i].pos[k] + ty.centre[k] - hands[h].pos[k]; d2 += d * d; }
                    const float reach = ty.radius + 0.12f * upm;
                    if (d2 < reach * reach && d2 < bestd) { bestd = d2; best = i; }
                }
                if (best >= 0) {
                    items[best].held = h;
                    items[best].touched = true;
                    for (int k = 0; k < 3; k++) items[best].grab_off[k] = items[best].pos[k] - hands[h].pos[k];
                    std::printf("[yard] hand %d picked up the %s\n", h, item_types[items[best].type].name);
                }
            }
            if (!grab && grab_was[h]) {                         // let go: throw with the hand's speed
                for (Item& it : items) {
                    if (it.held != h) continue;
                    it.held = -1;
                    if (hist.size() >= 2 && hist.back().t - hist.front().t > 1e-3) {
                        const float span = (float)(hist.back().t - hist.front().t);
                        for (int k = 0; k < 3; k++) it.vel[k] = (hist.back().pos[k] - hist.front().pos[k]) / span;
                    }
                    it.spin[0] = it.vel[2] * 0.3f; it.spin[2] = -it.vel[0] * 0.3f;
                    std::printf("[yard] hand %d let go: %.1f %.1f %.1f m/s\n", h, it.vel[0] / upm, it.vel[1] / upm, it.vel[2] / upm);
                }
            }
            grab_was[h] = grab;
        }

        for (Item& it : items) {
            if (it.type < 0) continue;                                    // eaten
            const ItemType& ty = item_types[it.type];
            if (it.held >= 0) {
                const hyp::vr_yard::Hand& hd = hands[it.held];
                if (!hd.valid) { it.held = -1; continue; }
                for (int k = 0; k < 3; k++) { it.pos[k] = hd.pos[k] + it.grab_off[k]; it.vel[k] = 0; }
                continue;
            }
            if (dt <= 0) continue;
            it.vel[1] -= g * dt;
            for (int k = 0; k < 3; k++) it.pos[k] += it.vel[k] * dt;
            rot_axis(it.rot, it.spin, std::sqrt(it.spin[0] * it.spin[0] + it.spin[1] * it.spin[1] + it.spin[2] * it.spin[2]) * dt);
            const bool ball = ty.kind == Kind::Ball;
            const float rest = hyp::vr_yard::GROUND_Y + ty.half_y - ty.centre[1];
            if (it.pos[1] <= rest) {                            // ground: bounce, then roll (ball) or settle
                it.pos[1] = rest;
                if (it.vel[1] < 0) it.vel[1] = (-it.vel[1] > 0.6f * upm) ? -it.vel[1] * (ball ? 0.6f : 0.25f) : 0.0f;
                const float fr = std::exp(-(ball ? 0.7f : 5.0f) * dt);
                it.vel[0] *= fr; it.vel[2] *= fr;
                if (ball) {                                     // rolling without slipping
                    const float r = ty.radius > 0.1f ? ty.radius : 1.0f;
                    it.spin[0] = it.vel[2] / r; it.spin[1] = 0; it.spin[2] = -it.vel[0] / r;
                } else {
                    for (float& s : it.spin) s *= std::exp(-8.0f * dt);
                }
            }
            // fence box and the house: reflect
            const float r = ty.radius;
            auto wall = [&](int axis, float lo, float hi) {
                if (it.pos[axis] < lo + r) { it.pos[axis] = lo + r; if (it.vel[axis] < 0) it.vel[axis] *= -0.5f; }
                if (it.pos[axis] > hi - r) { it.pos[axis] = hi - r; if (it.vel[axis] > 0) it.vel[axis] *= -0.5f; }
            };
            wall(0, YARD_X0, YARD_X1);
            wall(2, YARD_Z0, YARD_Z1);
            if (it.pos[0] > HOUSE_X0 - r && it.pos[0] < HOUSE_X1 + r && it.pos[2] < HOUSE_Z1 + r) {
                const float pen_z = HOUSE_Z1 + r - it.pos[2];
                const float pen_x0 = it.pos[0] - (HOUSE_X0 - r), pen_x1 = (HOUSE_X1 + r) - it.pos[0];
                if (pen_z <= pen_x0 && pen_z <= pen_x1) { it.pos[2] = HOUSE_Z1 + r; if (it.vel[2] < 0) it.vel[2] *= -0.5f; }
                else if (pen_x0 < pen_x1) { it.pos[0] = HOUSE_X0 - r; if (it.vel[0] > 0) it.vel[0] *= -0.5f; }
                else { it.pos[0] = HOUSE_X1 + r; if (it.vel[0] < 0) it.vel[0] *= -0.5f; }
            }
        }
    }
}

namespace {
    // ---- Pikachu goes after the items (VR title) ----
    // The title's own Pikachu (object at *0x800760A8: +0x00 scale xyz, +0x0C rotation xyz in degrees, +0x18
    // position) keeps running its title routine. While it chases, its drawn body parts (the top-level G_MTX
    // loads after G_DL <object + 0x4A0>, its setup list) get T = translate(-game pos) * rotY(our yaw - game
    // yaw) * translate(our pos), and the motion player plays walk / run / eat / happy.
    enum class PikaState { Idle, Chase, Eat, Happy, Home };
    struct Pika {
        PikaState state = PikaState::Idle;
        float pos[3] = {};          // where we show it (title world)
        float yaw = 0;              // heading (radians, 0 = +X)
        int target = -1;
        float timer = 0;
        int motion = -1;
        bool override_on = false;
    } pika;
    constexpr int MOT_WALK = 187, MOT_RUN = 153, MOT_EAT = 52, MOT_HAPPY = 64;
    // Heading of the game's Pikachu at rotation-Y 0, and the sign of its rotation (checked on the title).
    constexpr float PIKA_HEADING0 = 0.0f;             // faces +X at 0 degrees (checked: pi made it walk backwards)
    constexpr float PIKA_YAW_SIGN = -1.0f;

    struct Eaten { int item; float timer; float home[3]; };
    std::vector<Eaten> eaten;
    std::vector<std::array<float, 3>> item_home;

    float game_heading(float yaw_deg) { return PIKA_HEADING0 + PIKA_YAW_SIGN * yaw_deg * 3.14159265f / 180.0f; }

    void pika_motion(int m, bool repeat) {
        if (pika.motion == m) return;
        pika.motion = m;
        hyp::motion::set_repeat(repeat);
        hyp::motion::play_motion(m);
    }

    bool item_is_target(const Item& it, const float from[3], float upm) {
        if (it.held >= 0 || it.type < 0 || !it.touched) return false;
        const ItemType& ty = item_types[it.type];
        const float rest = hyp::vr_yard::GROUND_Y + ty.half_y - ty.centre[1];
        if (it.pos[1] > rest + 0.05f * upm) return false;                 // still in the air
        const float sp = std::sqrt(it.vel[0] * it.vel[0] + it.vel[2] * it.vel[2]);
        if (ty.kind != Kind::Ball && sp > 0.3f * upm) return false;      // food: only once it has stopped
        const float dx = it.pos[0] - from[0], dz = it.pos[2] - from[2];
        return dx * dx + dz * dz < (4.0f * upm) * (4.0f * upm);
    }

    // One step of Pikachu's behaviour. game_pos/game_yaw_deg: the title routine's Pikachu this frame.
    void step_pika(float dt, const float game_pos[3], float game_yaw_deg, float upm) {
        if (item_home.size() != items.size()) {
            item_home.clear();
            for (const Item& it : items) item_home.push_back({ it.pos[0], it.pos[1], it.pos[2] });
        }
        for (auto e = eaten.begin(); e != eaten.end();) {                // eaten food grows back where it was
            e->timer -= dt;
            if (e->timer <= 0) {
                Item& it = items[e->item];
                std::memcpy(it.pos, e->home, sizeof(e->home));
                for (float& v : it.vel) v = 0;
                it.type = -it.type - 1;                                  // visible again
                it.touched = false;
                e = eaten.erase(e);
            } else {
                ++e;
            }
        }
        auto pick_target = [&](const float from[3]) {
            int best = -1; float bd = 1e18f;
            for (int i = 0; i < (int)items.size(); i++) {
                if (!item_is_target(items[i], from, upm)) continue;
                const float dx = items[i].pos[0] - from[0], dz = items[i].pos[2] - from[2];
                if (dx * dx + dz * dz < bd) { bd = dx * dx + dz * dz; best = i; }
            }
            return best;
        };
        auto walk_to = [&](const float goal[3], float speed) {             // true when there
            const float dx = goal[0] - pika.pos[0], dz = goal[2] - pika.pos[2];
            const float d = std::sqrt(dx * dx + dz * dz);
            if (d > 1e-3f) {
                const float want = std::atan2(dz, dx);
                float diff = std::remainder(want - pika.yaw, 2.0f * 3.14159265f);
                const float turn = 8.0f * dt;
                pika.yaw += std::clamp(diff, -turn, turn);
            }
            const float stepd = std::min(d, speed * dt);
            if (d > 1e-3f) { pika.pos[0] += dx / d * stepd; pika.pos[2] += dz / d * stepd; }
            pika.pos[1] = game_pos[1];
            return d - stepd < 1e-3f;
        };

        switch (pika.state) {
        case PikaState::Idle: {
            const int t = pick_target(game_pos);
            if (t >= 0) {
                std::memcpy(pika.pos, game_pos, sizeof(pika.pos));
                pika.yaw = game_heading(game_yaw_deg);
                pika.target = t;
                pika.state = PikaState::Chase;
                pika.override_on = true;
                pika_motion(item_types[items[t].type].kind == Kind::Ball ? MOT_RUN : MOT_WALK, true);
                std::printf("[yard] Pikachu goes for the %s\n", item_types[items[t].type].name);
            }
            break;
        }
        case PikaState::Chase: {
            if (pika.target < 0 || !item_is_target(items[pika.target], pika.pos, upm)) {
                pika.target = pick_target(pika.pos);
                if (pika.target < 0) { pika.state = PikaState::Home; pika_motion(MOT_WALK, true); break; }
            }
            Item& it = items[pika.target];
            const ItemType& ty = item_types[it.type];
            const bool ball = ty.kind == Kind::Ball;
            float goal[3] = { it.pos[0], it.pos[1], it.pos[2] };
            const float dx = goal[0] - pika.pos[0], dz = goal[2] - pika.pos[2];
            const float d = std::sqrt(dx * dx + dz * dz), reach = ty.radius + 0.12f * upm;
            static float log_t = 0;
            log_t += dt;
            if (log_t > 1.0f) {
                log_t = 0;
                std::printf("[yard] Pikachu at (%.1f %.1f) -> %s at (%.1f %.1f %.1f), %.1f away\n", pika.pos[0], pika.pos[2], ty.name, it.pos[0], it.pos[1], it.pos[2], d);
            }
            if (d > reach + 0.4f) {                                       // margin: walk_to stops right at reach
                goal[0] -= dx / d * reach; goal[2] -= dz / d * reach;
                walk_to(goal, (ball ? 2.2f : 1.0f) * upm);
                pika_motion(ball ? MOT_RUN : MOT_WALK, true);
            } else if (ball) {                                           // kick it away from Pikachu
                const float f = 3.0f * upm;
                it.vel[0] = std::cos(pika.yaw) * f; it.vel[2] = std::sin(pika.yaw) * f; it.vel[1] = 1.5f * upm;
                pika.state = PikaState::Happy; pika.timer = 1.4f;
                pika_motion(MOT_HAPPY, false);
                std::printf("[yard] Pikachu kicks the ball\n");
            } else {
                pika.state = PikaState::Eat; pika.timer = 2.6f;
                pika_motion(MOT_EAT, false);
                std::printf("[yard] Pikachu eats the %s\n", ty.name);
            }
            break;
        }
        case PikaState::Eat:
            pika.timer -= dt;
            if (pika.timer <= 0) {
                Item& it = items[pika.target];
                if (it.type >= 0 && it.held < 0) {
                    eaten.push_back({ pika.target, 20.0f, { item_home[pika.target][0], item_home[pika.target][1], item_home[pika.target][2] } });
                    it.type = -it.type - 1;                              // hidden until it grows back
                }
                pika.state = PikaState::Happy; pika.timer = 1.4f;
                pika_motion(MOT_HAPPY, false);
            }
            break;
        case PikaState::Happy:
            pika.timer -= dt;
            if (pika.timer <= 0) {
                pika.target = pick_target(pika.pos);
                if (pika.target >= 0) {
                    pika.state = PikaState::Chase;
                    pika.motion = -1;
                } else {
                    pika.state = PikaState::Home;
                    pika_motion(MOT_WALK, true);
                }
            }
            break;
        case PikaState::Home: {
            const int t = pick_target(pika.pos);
            if (t >= 0) { pika.target = t; pika.state = PikaState::Chase; pika.motion = -1; break; }
            if (walk_to(game_pos, 1.0f * upm)) {
                float diff = std::remainder(game_heading(game_yaw_deg) - pika.yaw, 2.0f * 3.14159265f);
                pika.yaw += std::clamp(diff, -8.0f * dt, 8.0f * dt);
                if (std::fabs(diff) < 0.05f) {
                    pika.state = PikaState::Idle;
                    pika.override_on = false;
                    pika.motion = -1;
                    hyp::motion::stop();                                 // the title routine takes over again
                }
            }
            break;
        }
        }
        // keep Pikachu in the yard and out of the house
        pika.pos[0] = std::clamp(pika.pos[0], YARD_X0 + 1.5f, YARD_X1 - 1.5f);
        pika.pos[2] = std::clamp(pika.pos[2], YARD_Z0 + 1.5f, YARD_Z1 - 1.5f);
        if (pika.pos[0] > HOUSE_X0 - 1.5f && pika.pos[0] < HOUSE_X1 + 1.5f && pika.pos[2] < HOUSE_Z1 + 1.5f) pika.pos[2] = HOUSE_Z1 + 1.5f;
    }

    float read_f32(const uint8_t* rdram, uint32_t a) { const uint32_t w = rd(rdram, a); float f; std::memcpy(&f, &w, 4); return f; }

    void read_mtx(const uint8_t* rdram, uint32_t addr, float m[16]) {
        for (int i = 0; i < 8; i++) {
            const uint32_t iw = rd(rdram, addr + i * 4), fw = rd(rdram, addr + 32 + i * 4);
            m[i * 2] = (float)((int32_t)((iw & 0xFFFF0000u) | (fw >> 16))) / 65536.0f;
            m[i * 2 + 1] = (float)((int32_t)((iw << 16) | (fw & 0xFFFFu))) / 65536.0f;
        }
    }

    struct PikaMtx { bool valid = false; std::array<uint32_t, 16> written{}; float original[16]; };
    std::unordered_map<uint32_t, PikaMtx> pika_written;      // part matrix address -> what we wrote + the game's original

    // Moves the title Pikachu's drawn parts to pika.pos / pika.yaw (top-level matrices after its setup list).
    void place_pikachu(uint8_t* rdram, uint32_t dl_addr, uint32_t setup_dl, const float game_pos[3], float game_yaw_deg) {
        const float dy = pika.yaw - game_heading(game_yaw_deg);
        // row vectors: v' = (v - G) * R + P, R = rotation by dy about +Y (heading measured from +X toward +Z)
        const float c = std::cos(dy), s = std::sin(dy);
        const float R[16] = { c, 0, s, 0,  0, 1, 0, 0,  -s, 0, c, 0,  0, 0, 0, 1 };
        float T1[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -game_pos[0], -game_pos[1], -game_pos[2], 1 };
        float T[16];
        mat_mul(T1, R, T);
        T[12] += pika.pos[0]; T[13] += pika.pos[1]; T[14] += pika.pos[2];
        // Walk the frame: Pikachu's draw calls are the top-level G_DL calls after its setup list (double-buffered:
        // object + 0x4A0 / + 0x4E0) up to the next object's setup list. Inside them (any depth, segments
        // resolved) every G_MTX *load* of the modelview is moved once per frame: the part matrices at the top
        // level and the skinning matrices loaded inside the part lists (segment 7). G_MTX mul are relative.
        uint32_t segs[16] = {};
        auto resolve = [&](uint32_t a) { return (a & 0x80000000u) ? (a & 0x7FFFFF) : ((segs[(a >> 24) & 15] + (a & 0xFFFFFF)) & 0x7FFFFF); };
        std::vector<uint32_t> done;
        auto move_matrix = [&](uint32_t a) {
            if (std::find(done.begin(), done.end(), a) != done.end()) return;
            done.push_back(a);
            // The game doesn't rewrite every matrix each frame: one that still holds what we wrote is moved
            // again from its remembered original, so no part lags behind (or gets moved twice).
            std::array<uint32_t, 16> now_words;
            for (int k = 0; k < 16; k++) now_words[k] = rd(rdram, a + k * 4);
            PikaMtx& pm = pika_written[a];
            if (!pm.valid || pm.written != now_words) read_mtx(rdram, a, pm.original);
            float o[16];
            mat_mul(pm.original, T, o);
            write_mtx(rdram, a, o);
            for (int k = 0; k < 16; k++) pm.written[k] = rd(rdram, a + k * 4);
            pm.valid = true;
        };
        const uint32_t a0 = setup_dl & 0x7FFFFF;
        uint32_t stack[16];
        int depth = 0;
        bool in_pika = false;
        uint32_t pc = dl_addr & 0x7FFFFF;
        for (int n = 0; n < 60000; n++) {
            const uint32_t w0 = rd(rdram, pc), w1 = rd(rdram, pc + 4);
            const uint8_t op = w0 >> 24;
            pc += 8;
            if (op == 0xDF) {
                if (depth == 0) break;
                pc = stack[--depth];
                continue;
            }
            if (op == 0xDB && ((w0 >> 16) & 0xFF) == 0x06) { segs[((w0 & 0xFFFF) / 4) & 15] = w1 & 0x7FFFFF; continue; }
            if (op == 0xDE) {
                if (depth == 0 && (w1 & 0xFF000000u) == 0x80000000u) {
                    const uint32_t t = w1 & 0x7FFFFF;
                    in_pika = (t == a0) || (t == a0 + 0x40);
                }
                if (in_pika && depth < 15) {                              // follow Pikachu's lists
                    if (((w0 >> 16) & 0xFF) == 0) stack[depth++] = pc;    // G_DL push (else branch: no return)
                    pc = resolve(w1);
                }
                continue;
            }
            if (op == 0xDA && in_pika) {
                const uint32_t p = (w0 & 0xFF) ^ 1;
                if (!(p & 4) && (p & 2) && done.size() < 256) move_matrix(resolve(w1));
            }
        }
    }
}

void hyp::vr_yard::set_hands(const Hand hands[2], float units_per_metre) {
    static auto last_log = std::chrono::steady_clock::now();
    if (std::getenv("HYP_YARD_DEBUG") && std::chrono::steady_clock::now() - last_log > std::chrono::seconds(3)) {
        last_log = std::chrono::steady_clock::now();
        for (int h = 0; h < 2; h++)
            std::printf("[yard] hand %d %s at (%.1f %.1f %.1f) = %.2f m above ground, %.2f m ahead%s\n", h, hands[h].valid ? "valid" : "invalid",
                hands[h].pos[0], hands[h].pos[1], hands[h].pos[2], (hands[h].pos[1] - GROUND_Y) / units_per_metre,
                (hands[h].pos[0] - STAND_ORIGIN[0]) / units_per_metre, hands[h].grab ? ", grab" : "");
    }
    std::lock_guard l{ hand_mutex };
    hands_now[0] = hands[0]; hands_now[1] = hands[1];
    hands_upm = units_per_metre;
}

void hyp::vr_yard::debug_toss(int item, float vx, float vy, float vz) {
    std::lock_guard l{ toss_mutex };
    tosses.push_back({ item, { vx, vy, vz } });
}

bool hyp::vr_yard::title_active() { return enabled() && hyp_current_stage() == 19; }

void hyp::vr_yard::set_enabled(bool on) { enabled_flag = on; }

bool hyp::vr_yard::enabled() {
    static const bool env = std::getenv("HYP_YARD_TITLE") != nullptr && std::atoi(std::getenv("HYP_YARD_TITLE")) != 0;
    static const bool env_off = std::getenv("HYP_YARD_TITLE") != nullptr && std::atoi(std::getenv("HYP_YARD_TITLE")) == 0;
    return !env_off && (env || enabled_flag.load());
}

static void dbg_count(int k) {      // debug: how many title frames got patched / were repeats / had no patch point
    static int c[3] = {}, total = 0;
    c[k]++;
    if (++total % 120 == 0 && std::getenv("HYP_YARD_DEBUG")) std::printf("[yard] frames: patched %d, repeats %d, no patch point %d\n", c[0], c[1], c[2]);
}

bool hyp::vr_yard::inject(uint8_t* rdram, uint32_t dl_addr) {
    std::lock_guard lock{ mutex };
    if (load_failed) return false;
    if (!loaded) {
        if (!load_from_rom()) {
            load_failed = true;
            std::printf("[yard] could not build the Front Yard from the ROM\n");
            return false;
        }
        loaded = true;
        std::printf("[yard] Front Yard ready: %zu pieces, level %zu bytes\n", sizeof(pieces) / sizeof(pieces[0]), seg4.size());
    }

    // Find the patch point. Title frame layout (top level): painting, G_MTX projection, painting again,
    // G_TEXTURE + the logo's texture rectangles, G_DL 0x0100C890 + Pikachu/Butterfree, HUD. The yard goes
    // in front of the logo's G_TEXTURE (first G_TEXTURE after the projection that follows a painting
    // rectangle), so the painting stays behind it as the sky and the logo is drawn over it. If that isn't
    // found before 0x0100C890, the yard goes in front of 0x0100C890 instead (logo behind the yard). Frames
    // without 0x0100C890 after the projection (no Pikachu/Butterfree) are left alone.
    uint32_t seg[16] = {}, seg_at_logo[16] = {};
    uint32_t pc = dl_addr & 0x7FFFFF, patch = 0, logo = 0;
    bool saw_projection = false;
    int rects_after_projection = 0;
    for (int n = 0; n < 20000; n++) {
        const uint32_t w0 = rd(rdram, pc), w1 = rd(rdram, pc + 4);
        const uint8_t op = w0 >> 24;
        if (op == 0xDF) break;
        if (op == 0xDE && w1 == (0x80000000u | DL_ADDR)) { dbg_count(1); return true; }   // already patched this frame
        if (op == 0xDB && ((w0 >> 16) & 0xFF) == 0x06) seg[((w0 & 0xFFFF) / 4) & 0xF] = w1 & 0x7FFFFF;
        if (op == 0xDA && (((w0 & 0xFF) ^ 1) & 4)) saw_projection = true;
        if (op == 0xE4 && saw_projection) rects_after_projection++;            // G_TEXRECT
        if (op == 0xD7 && saw_projection && rects_after_projection > 0 && logo == 0) {   // G_TEXTURE: logo
            logo = pc;
            std::memcpy(seg_at_logo, seg, sizeof(seg));
        }
        if (op == 0xDE && w1 == 0x0100C890 && saw_projection) {
            patch = logo ? logo : pc;
            if (logo) std::memcpy(seg, seg_at_logo, sizeof(seg));
            break;
        }
        pc += 8;
    }
    if (patch == 0) { dbg_count(2); return false; }
    dbg_count(0);
    const uint32_t replaced0 = rd(rdram, patch), replaced1 = rd(rdram, patch + 4);

    // Data (rewritten every frame: cheap, and survives anything the game does to that memory).
    copy_block(rdram, SEG1_ADDR, seg1);
    copy_block(rdram, SEG4_ADDR, seg4);

    const Xform x = transform();
    const float cam[3] = { 20.007f, 4.996f, 40.01f };          // title camera position (title world)
    const float yaw = x.yaw_deg * 3.14159265f / 180.0f, c = std::cos(yaw), s = std::sin(yaw);
    // T = translate(-off) * scale(1/k) * translate(-cam) * rotY(yaw) * translate(cam), row-vector order.
    float t1[16] = { 1 / x.k, 0, 0, 0, 0, 1 / x.k, 0, 0, 0, 0, 1 / x.k, 0,
                     -x.off[0] / x.k - cam[0], -x.off[1] / x.k - cam[1], -x.off[2] / x.k - cam[2], 1 };
    float r[16] = { c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, cam[0], cam[1], cam[2], 1 };
    float T[16];
    mat_mul(t1, r, T);

    uint32_t d = DL_ADDR;
    auto emit = [&](uint32_t w0, uint32_t w1) { wr(rdram, d, w0); wr(rdram, d + 4, w1); d += 8; };
    emit(0xDB060004, SEG1_ADDR);                                // segment 1 = materials
    emit(0xDB060010, SEG4_ADDR);                                // segment 4 = yard level
    emit(0xDE000000, 0x0100C7E0);                               // the level renderer's setup lists
    emit(0xDE000000, 0x0100C890);
    for (size_t i = 0; i < sizeof(pieces) / sizeof(pieces[0]); i++) {
        float m[16];
        mat_mul(pieces[i].m, T, m);
        const uint32_t ma = MTX_ADDR + (uint32_t)i * 64;
        write_mtx(rdram, ma, m);
        emit(0xDE000000, 0x0100C858);
        emit(0xDA380003, ma);                                   // G_MTX load modelview
        emit(0xDE000000, pieces[i].dl);
    }

    // Items (VR only: they need hands). Already in title-world coordinates.
    if (hyp::vr::enabled()) {
        if (items.empty()) spawn_items();
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const float dt_frame = stepped ? std::min(0.05f, std::chrono::duration<float>(std::chrono::steady_clock::now() - last_step).count()) : 0.0f;
        step_items(now);
        // Pikachu: the title routine's object, then our behaviour on top
        const uint32_t obj = rd(rdram, 0x000760A8);
        if ((obj & 0xFF000000u) == 0x80000000u) {
            const float gp[3] = { read_f32(rdram, obj + 0x18), read_f32(rdram, obj + 0x1C), read_f32(rdram, obj + 0x20) };
            const float gyaw = read_f32(rdram, obj + 0x10);
            step_pika(dt_frame, gp, gyaw, hands_upm);
            if (pika.override_on) place_pikachu(rdram, dl_addr, obj + 0x4A0, gp, gyaw);
        }
        for (size_t i = 0; i < items.size(); i++) {
            const Item& it = items[i];
            if (it.type < 0) continue;                                   // eaten (grows back later)
            const float s = 0.01f;
            const float m[16] = { it.rot[0] * s, it.rot[1] * s, it.rot[2] * s, 0,
                                  it.rot[3] * s, it.rot[4] * s, it.rot[5] * s, 0,
                                  it.rot[6] * s, it.rot[7] * s, it.rot[8] * s, 0,
                                  it.pos[0], it.pos[1], it.pos[2], 1 };
            const uint32_t ma = ITEM_MTX_ADDR + (uint32_t)i * 64;
            write_mtx(rdram, ma, m);
            emit(0xDE000000, 0x0100C858);
            emit(0xDA380003, ma);
            emit(0xDE000000, item_types[it.type].dl);
        }
    }
    emit(0xDB060004, seg[1]);                                   // the title's own segments back
    emit(0xDB060010, seg[4]);
    emit(replaced0, replaced1);
    emit(0xDF000000, 0);
    wr(rdram, patch, 0xDE000000);
    wr(rdram, patch + 4, 0x80000000u | DL_ADDR);
    return true;
}
