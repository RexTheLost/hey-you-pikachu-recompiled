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

#include <librecomp/game.hpp>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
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
}

void hyp::vr_yard::set_enabled(bool on) { enabled_flag = on; }

bool hyp::vr_yard::enabled() {
    static const bool env = std::getenv("HYP_YARD_TITLE") != nullptr && std::atoi(std::getenv("HYP_YARD_TITLE")) != 0;
    static const bool env_off = std::getenv("HYP_YARD_TITLE") != nullptr && std::atoi(std::getenv("HYP_YARD_TITLE")) == 0;
    return !env_off && (env || enabled_flag.load());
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
        if (op == 0xDE && w1 == (0x80000000u | DL_ADDR)) return true;        // already patched this frame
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
    if (patch == 0) return false;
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
    emit(0xDB060004, seg[1]);                                   // the title's own segments back
    emit(0xDB060010, seg[4]);
    emit(replaced0, replaced1);
    emit(0xDF000000, 0);
    wr(rdram, patch, 0xDE000000);
    wr(rdram, patch + 4, 0x80000000u | DL_ADDR);
    return true;
}
