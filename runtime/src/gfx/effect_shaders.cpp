#include "effect_shaders.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>

#include "../mods/botw_formats.h"

namespace gfx::effects {
namespace fmt = mods::formats;
using fmt::be32;

namespace {
// GX2VertexShader / GX2PixelShader (gx2_shader_regs.cpp); strings and tables are offsets in the header under
// a tag in the top 12 bits
constexpr size_t kVsHeader = 0x134, kPsHeader = 0xE8;
constexpr size_t kVsSamplers = 0xFC, kVsAttributes = 0x104, kPsSamplers = 0xD0;
constexpr uint32_t kOffset = 0xFFFFF;
// emitter fields, from the emitter's data
constexpr size_t kEmitterVs = 0x914, kEmitterPs[3] = {0x918, 0x91C, 0x920}, kEmitterPath = 0x92F;
// render state, one byte each: blending on, depth test on, its function, depth write, alpha test on, its
// function, blend type
constexpr size_t kEmitterState = 0x898;
constexpr uint8_t kPathOpaque = 4;  // the G-buffer; the other paths draw into the lit scene

struct Layout {
    const char* name;
    uint8_t buffer, endian, instanced;
    uint32_t offset, format, select;
};
// The effect library's vertex layout, in the order it writes the attributes: per vertex buffers 0-7 and 12-15
// (16 bytes), per particle 8 (48 bytes), 9 (176 bytes), 10 and 11. Buffers 10 and 11 are the library's stream
// output, already in the GPU's byte order.
constexpr Layout kLayout[] = {
    {"sysPosAttr", 0, 3, 0, 0, 0x813, 0x10203},
    {"sysNormalAttr", 2, 3, 0, 0, 0x811, 0x10205},
    {"sysTangentAttr", 15, 3, 0, 0, 0x813, 0x10203},
    {"sysVertexColor0Attr", 3, 3, 0, 0, 0x813, 0x10203},
    {"sysTexCoordAttr", 5, 3, 0, 0, 0x813, 0x10203},
    {"sysInPos", 10, 0, 1, 0, 0x813, 0x10203},
    {"sysInVec", 11, 0, 1, 0, 0x813, 0x10203},
    {"sysLocalPosAttr", 8, 3, 1, 0, 0x813, 0x10203},
    {"sysLocalVecAttr", 8, 3, 1, 16, 0x813, 0x10203},
    {"sysLocalDiffAttr", 8, 3, 1, 32, 0x813, 0x10203},
    {"sysScaleAttr", 9, 3, 1, 0, 0x813, 0x10203},
    {"sysRandomAttr", 9, 3, 1, 16, 0x813, 0x10203},
    {"sysInitRotateAttr", 9, 3, 1, 32, 0x813, 0x10203},
    {"sysColor0Attr", 9, 3, 1, 48, 0x813, 0x10203},
    {"sysEmtMat0Attr", 9, 3, 1, 80, 0x813, 0x10203},
    {"sysEmtMat1Attr", 9, 3, 1, 96, 0x813, 0x10203},
    {"sysEmtMat2Attr", 9, 3, 1, 112, 0x813, 0x10203},
    {"sysEmtRTMat0Attr", 9, 3, 1, 128, 0x813, 0x10203},
    {"sysEmtRTMat1Attr", 9, 3, 1, 144, 0x813, 0x10203},
    {"sysEmtRTMat2Attr", 9, 3, 1, 160, 0x813, 0x10203},
    {"sysEmitterPluginAttr0", 6, 3, 0, 0, 0x813, 0x10203},
    {"sysEmitterPluginAttr1", 7, 3, 0, 0, 0x813, 0x10203},
    {"sysEmitterPluginAttr2", 12, 3, 0, 0, 0x813, 0x10203},
    {"sysEmitterPluginAttr3", 13, 3, 0, 0, 0x813, 0x10203},
    {"sysEmitterPluginAttr4", 14, 3, 0, 0, 0x813, 0x10203},
};
constexpr uint32_t stride_of(uint32_t buffer) { return buffer == 8 ? 48 : buffer == 9 ? 176 : 16; }

// adds programs and draws once each
struct Builder {
    std::map<std::pair<bool, std::vector<uint8_t>>, uint32_t> programs;
    std::set<std::tuple<uint32_t, uint32_t, uint8_t, uint8_t, bool, bool, uint8_t>> draws;
    static auto key(const Draw& d) { return std::tuple(d.vs, d.ps, uint8_t(d.target), d.blend, d.blending, d.depthTest, d.alphaTest); }
    uint32_t program(Collection& out, Program&& p) {
        auto [it, added] = programs.try_emplace({p.vertex, p.code}, uint32_t(out.programs.size()));
        if (added) out.programs.push_back(std::move(p));
        return it->second;
    }
    void draw(Collection& out, const Draw& d) {
        if (draws.insert(key(d)).second) out.draws.push_back(d);
    }
};

// the vertex and pixel programs of a GFX2 block
bool read_gfx2(const uint8_t* d, size_t n, std::vector<Program>& vs, std::vector<Program>& ps) {
    if (n < 0x20 || std::memcmp(d, "Gfx2", 4)) return false;
    size_t o = be32(d + 4);
    const uint8_t* header = nullptr;
    size_t headerSize = 0;
    bool vertex = false;
    while (o <= n && n - o >= 0x18 && !std::memcmp(d + o, "BLK{", 4)) {
        const size_t head = be32(d + o + 4), type = be32(d + o + 16), size = be32(d + o + 20);
        if (head < 0x18 || head > n - o || size > n - o - head) return false;
        const uint8_t* data = d + o + head;
        if (type == 1) return true;  // end of file
        if (type == 3 || type == 6) {
            header = data, headerSize = size, vertex = type == 3;
        } else if ((type == 5 || type == 7) && header && vertex == (type == 5)) {
            if (headerSize < (vertex ? kVsHeader : kPsHeader) || !size) return false;
            Program p;
            p.vertex = vertex;
            p.header.assign(header, header + headerSize);
            p.code.assign(data, data + size);
            (vertex ? vs : ps).push_back(std::move(p));
            header = nullptr;
        }
        o += head + size;
    }
    return !vs.empty() && !ps.empty();
}

bool read_set(const uint8_t* d, size_t n, Collection& out, Builder& b) {
    if (n < 0x40 || std::memcmp(d, "EFTB", 4)) return false;
    static constexpr char kGfx2[] = "Gfx2", kEmitter[] = "EMTR";
    const uint8_t* end = d + n;
    const uint8_t* gfx = std::search(d, end, kGfx2, kGfx2 + 4);
    if (gfx == end) return true;  // a set without particles of its own
    std::vector<Program> vs, ps;
    if (!read_gfx2(gfx, size_t(end - gfx), vs, ps)) return false;
    std::vector<int64_t> vsIndex(vs.size(), -1), psIndex(ps.size(), -1);
    auto add = [&](std::vector<Program>& list, std::vector<int64_t>& index, uint32_t i) {
        if (index[i] < 0) index[i] = b.program(out, Program(list[i]));
        return uint32_t(index[i]);
    };
    for (const uint8_t* e = std::search(d, gfx, kEmitter, kEmitter + 4); e != gfx; e = std::search(e + 4, gfx, kEmitter, kEmitter + 4)) {
        if (size_t(gfx - e) < 0x20) break;
        const size_t size = be32(e + 4), head = be32(e + 20);
        if (head > size_t(gfx - e) || size > size_t(gfx - e) - head || size <= kEmitterPath) continue;
        const uint8_t* data = e + head;
        const uint32_t v = be32(data + kEmitterVs);
        const uint8_t path = data[kEmitterPath];
        const uint8_t* state = data + kEmitterState;
        if (v >= vs.size()) continue;
        for (int pass = 0; pass < 3; pass++) {
            const uint32_t p = be32(data + kEmitterPs[pass]);
            if (p >= ps.size() || (pass && !p)) continue;
            // the second pass's target was never seen in play; an opaque particle's third is its shadow
            if (pass == 1 || (pass == 2 && path != kPathOpaque)) continue;
            Draw draw;
            draw.vs = add(vs, vsIndex, v);
            draw.ps = add(ps, psIndex, p);
            draw.blending = state[0] != 0;
            draw.depthTest = state[1] != 0;
            draw.alphaTest = state[4] ? 8 | (state[5] & 7) : 0;
            draw.blend = state[6];
            const uint32_t outputs = be32(ps[p].header.data() + 37 * 4);  // CB_SHADER_MASK
            if (pass == 2) {
                draw.target = Target::Shadow, draw.blend = 0, draw.depthTest = true;
                b.draw(out, draw);
            } else if (path == kPathOpaque && outputs != 0xF) {
                for (Target t : {Target::GBuffer, Target::GBufferAll}) draw.target = t, b.draw(out, draw);
            } else {  // which of the two depends on the game's effect resolution at the time
                for (Target t : {Target::Scene, Target::SceneHalf}) draw.target = t, b.draw(out, draw);
            }
        }
    }
    return true;
}

// calls back for every effect set in a file: Yaz0 and SARC nesting
template <class F>
void walk(const uint8_t* d, size_t n, F&& found, int depth = 0) {
    if (depth > 6 || n < 4) return;
    if (fmt::is_yaz0(d, n)) {
        fmt::Bytes raw;
        if (fmt::yaz0_decode(d, n, raw)) walk(raw.data(), raw.size(), found, depth + 1);
    } else if (fmt::is_sarc(d, n)) {
        fmt::Sarc s;
        if (!fmt::sarc_parse(d, n, s)) return;
        for (const auto& e : s.entries) {
            const uint8_t* f = d + e.offset;
            // only archives and effect sets: a pack is mostly models, sound and scripts
            if (fmt::is_yaz0(f, e.size) && !std::string_view(e.name).ends_with(".sesetlist") && !std::string_view(e.name).ends_with("pack") &&
                !std::string_view(e.name).ends_with("arc"))
                continue;
            walk(f, e.size, found, depth + 1);
        }
    } else if (!std::memcmp(d, "EFTB", 4)) {
        found(d, n);
    }
}

// (name, value) tables of a header: count, then a tagged offset
bool table(const Program& p, size_t at, size_t entry, uint32_t& count, size_t& offset) {
    if (p.header.size() < at + 8) return false;
    count = be32(&p.header[at]);
    offset = be32(&p.header[at + 4]) & kOffset;
    return count <= 64 && offset <= p.header.size() && count * entry <= p.header.size() - offset;
}
}  // namespace

bool read_set(const uint8_t* d, size_t n, Collection& out) {
    Builder b;
    for (uint32_t i = 0; i < out.programs.size(); i++) b.programs[{out.programs[i].vertex, out.programs[i].code}] = i;
    for (const Draw& r : out.draws) b.draws.insert(Builder::key(r));
    return read_set(d, n, out, b);
}

Collection collect(const std::vector<std::string>& contentDirs) {
    namespace fs = std::filesystem;
    std::vector<fs::path> files;
    for (const std::string& dir : contentDirs) {
        std::error_code ec;
        for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string ext = it->path().extension().string();
            if (ext == ".sesetlist" || ext == ".pack" || ext == ".sbeventpack") files.push_back(it->path());
        }
    }
    std::sort(files.begin(), files.end());
    // the sets are read on several threads and added in file order, so a run always gives the same list
    std::vector<std::vector<fmt::Bytes>> sets(files.size());
    std::atomic<size_t> next{0}, unreadable{0};
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < std::clamp(std::thread::hardware_concurrency(), 1u, 8u); t++)
        pool.emplace_back([&] {
            for (size_t i; (i = next++) < files.size();) {
                std::ifstream f(files[i], std::ios::binary);
                fmt::Bytes data((std::istreambuf_iterator<char>(f)), {});
                if (!f && data.empty()) { unreadable++; continue; }
                walk(data.data(), data.size(), [&](const uint8_t* d, size_t n) { sets[i].emplace_back(d, d + n); });
            }
        });
    for (auto& t : pool) t.join();
    Collection out;
    Builder b;
    out.files = files.size();
    out.unreadable = unreadable;
    for (auto& list : sets)
        for (auto& s : list) {
            out.sets++;
            if (!read_set(s.data(), s.size(), out, b)) out.unreadable++;
        }
    return out;
}

std::vector<Attribute> attributes(const Program& vs) {
    std::vector<Attribute> out;
    uint32_t n;
    size_t o;
    if (!vs.vertex || !table(vs, kVsAttributes, 16, n, o)) return out;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* e = &vs.header[o + i * 16];
        const size_t name = be32(e) & kOffset;
        if (name >= vs.header.size()) return {};
        const char* s = (const char*)&vs.header[name];
        out.push_back({std::string(s, strnlen(s, vs.header.size() - name)), be32(e + 12)});
    }
    return out;
}

std::vector<Sampler> samplers(const Program& p) {
    std::vector<Sampler> out;
    uint32_t n;
    size_t o;
    if (!table(p, p.vertex ? kVsSamplers : kPsSamplers, 12, n, o)) return out;
    for (uint32_t i = 0; i < n; i++) out.push_back({be32(&p.header[o + i * 12 + 4]), be32(&p.header[o + i * 12 + 8])});
    return out;
}

uint32_t texture_dim(uint32_t type) {
    switch (type) {
    case 0: return 0;           // 1D
    case 2: case 9: return 2;   // 3D
    case 3: case 4: return 3;   // cube: the declared type of the cube samplers BotW binds is 4
    case 5: case 12: return 5;  // 2D array, with depth compare
    default: return 1;          // 2D, with depth compare
    }
}

std::vector<uint8_t> fetch_shader(const Program& vs, uint32_t strides[16]) {
    std::fill(strides, strides + 16, 0u);
    const auto attrs = attributes(vs);
    std::vector<uint8_t> out(16 + attrs.size() * 16);
    fmt::put32(&out[0], 0x57574653);  // kFetchMagic, gx2_resources.cpp
    fmt::put32(&out[4], uint32_t(attrs.size()));
    size_t n = 0;
    for (const Layout& l : kLayout)
        for (const Attribute& a : attrs) {
            if (a.name != l.name) continue;
            uint8_t* e = &out[16 + 16 * n++];
            fmt::put32(e, (a.location & 0xFF) | uint32_t(l.buffer) << 8 | uint32_t(l.instanced) << 16 | uint32_t(l.endian) << 24);
            fmt::put32(e + 4, l.offset);
            fmt::put32(e + 8, l.format | uint32_t(l.instanced) << 16);
            fmt::put32(e + 12, l.select);
            strides[l.buffer] = stride_of(l.buffer);
        }
    if (attrs.empty() || n != attrs.size()) return {};
    return out;
}

Blend blend_state(const Draw& d) {
    const Target target = d.target;
    const uint8_t blend = d.blend;
    const uint32_t control = d.blending ? 0xCC0100 : 0xCC0000;
    if (target == Target::Shadow) return {0x05040504, 0xCC0000, 0};
    // colour: source factor, operation, destination factor; the half-resolution buffer blends alpha by itself
    static constexpr uint32_t kColor[] = {0x0504, 0x0104, 0x0504, 0x0200, 0x0564};
    const uint32_t color = kColor[blend < 5 ? blend : 0];
    if (target == Target::GBuffer || target == Target::GBufferAll)
        return {color << 16 | color, 0xCC0000, target == Target::GBuffer ? 0xF0F0FFu : 0xF0F0F0FFu};
    if (target == Target::SceneHalf) {
        const uint32_t alpha = blend == 0 || blend == 2 ? 0x2500u : 0x2100u;
        return {alpha << 16 | color, control, 0xFFFFFFFF};
    }
    if (blend == 3) return {0x01090200, control, 0xF};
    return {color << 16 | color, control, 0xF};
}

const uint32_t* target_formats(Target target) {
    static constexpr uint32_t kFormats[][9] = {
        {0x816, 0, 0, 0, 0, 0, 0, 0, 0x80E},
        {0x820, 0, 0, 0, 0, 0, 0, 0, 0x80E},
        {0x7, 0x41A, 0, 0x1A, 0, 0x816, 0, 0, 0x80E},
        {0x7, 0x41A, 0, 0x1A, 0, 0x816, 0, 0, 0x80E},
        {0, 0, 0, 0, 0, 0, 0, 0, 0x5},
    };
    return kFormats[size_t(target)];
}

}  // namespace gfx::effects
