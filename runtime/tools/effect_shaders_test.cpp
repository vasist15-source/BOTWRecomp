// effect_shaders.cpp on a made-up effect set: programs and draws found, the vertex layout, the render state,
// archives, and damaged data (every truncation, every byte broken) read without going out of bounds
#include "gfx/effect_shaders.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "mods/botw_formats.h"
#undef NDEBUG
using namespace gfx::effects;
using Bytes = std::vector<uint8_t>;
namespace fmt = mods::formats;

static void put(Bytes& b, uint32_t v) { b.resize(b.size() + 4); fmt::put32(&b[b.size() - 4], v); }
static void block(Bytes& b, uint32_t type, const Bytes& data) {
    const char tag[] = "BLK{";
    b.insert(b.end(), tag, tag + 4);
    for (uint32_t v : {0x20u, 1u, 0u, type, uint32_t(data.size()), 0u, 0u}) put(b, v);
    b.insert(b.end(), data.begin(), data.end());
}
// a GX2VertexShader with the named attributes at locations 0, 1, ... and one 2D array sampler on unit 5
static Bytes vertex_header(std::initializer_list<const char*> names) {
    Bytes h(0x134);
    const uint32_t table = 0x134, sampler = table + uint32_t(names.size()) * 16;
    h.resize(sampler + 12);
    uint32_t i = 0;
    for (const char* n : names) {
        const uint32_t at = uint32_t(h.size());
        h.insert(h.end(), n, n + strlen(n) + 1);
        fmt::put32(&h[table + i * 16], 0xCA700000 | at);
        fmt::put32(&h[table + i * 16 + 4], 11);
        fmt::put32(&h[table + i * 16 + 12], i);
        i++;
    }
    fmt::put32(&h[0x104], i), fmt::put32(&h[0x108], 0xD0600000 | table);
    fmt::put32(&h[0xFC], 1), fmt::put32(&h[0x100], 0xD0600000 | sampler);
    fmt::put32(&h[sampler + 4], 5), fmt::put32(&h[sampler + 8], 5);
    return h;
}
static Bytes pixel_header(uint32_t outputs) {
    Bytes h(0xE8);
    fmt::put32(&h[37 * 4], outputs);
    return h;
}
struct Emitter { uint32_t vs, ps, ps2, ps3; uint8_t path, blending, depth, alpha, func, blend; };
static Bytes effect_set(std::initializer_list<Emitter> emitters) {
    Bytes b(0x40);
    memcpy(b.data(), "EFTB", 4);
    for (const Emitter& e : emitters) {
        const size_t at = b.size();
        b.resize(at + 0x30 + 0x940);
        memcpy(&b[at], "EMTR", 4);
        fmt::put32(&b[at + 4], 0x940), fmt::put32(&b[at + 20], 0x30);
        uint8_t* d = &b[at + 0x30];
        fmt::put32(d + 0x914, e.vs), fmt::put32(d + 0x918, e.ps), fmt::put32(d + 0x91C, e.ps2), fmt::put32(d + 0x920, e.ps3);
        d[0x92F] = e.path, d[0x898] = e.blending, d[0x899] = e.depth, d[0x89C] = e.alpha, d[0x89D] = e.func, d[0x89E] = e.blend;
    }
    const char tag[] = "Gfx2";
    b.insert(b.end(), tag, tag + 4);
    put(b, 0x20);
    b.resize(b.size() + 0x18);
    block(b, 3, vertex_header({"sysScaleAttr", "sysPosAttr"}));
    block(b, 2, Bytes(12));
    block(b, 5, Bytes(64, 1));
    block(b, 3, vertex_header({"somethingElse"}));
    block(b, 5, Bytes(64, 2));
    block(b, 6, pixel_header(0xF));
    block(b, 7, Bytes(64, 1));  // the vertex program's bytes: another program all the same
    block(b, 6, pixel_header(0xF0F0FF));
    block(b, 7, Bytes(64, 4));
    block(b, 6, pixel_header(0xF));
    block(b, 7, Bytes(64, 5));
    block(b, 1, {});
    return b;
}

int main() {
    const Bytes set = effect_set({{0, 0, 0, 0, 0, 1, 1, 1, 4, 1}, {0, 0, 0, 0, 3, 1, 1, 1, 4, 1}, {1, 1, 0, 2, 4, 0, 1, 0, 4, 0}, {9, 0, 0, 0, 0, 1, 1, 1, 4, 0}});
    Collection c;
    assert(read_set(set.data(), set.size(), c));
    assert(c.programs.size() == 5);
    // an additive draw for both scene buffers (its twin on another path is the same), the opaque one for both
    // G-buffer masks and its shadow; the emitter with a wrong index left out
    assert(c.draws.size() == 5);
    assert(c.draws[0].target == Target::Scene && c.draws[1].target == Target::SceneHalf && c.draws[0].blend == 1 && c.draws[0].alphaTest == 0xC);
    assert(c.draws[2].target == Target::GBuffer && c.draws[3].target == Target::GBufferAll && c.draws[4].target == Target::Shadow);
    assert(!c.draws[2].blending && c.draws[2].alphaTest == 0);
    assert(read_set(set.data(), set.size(), c) && c.programs.size() == 5 && c.draws.size() == 5);  // again: nothing new

    assert(blend_state(c.draws[0]).blend0 == 0x01040104 && blend_state(c.draws[0]).targetMask == 0xF);
    assert(blend_state(c.draws[1]).blend0 == 0x21000104 && blend_state(c.draws[1]).colorControl == 0xCC0100);
    assert(blend_state(c.draws[2]).colorControl == 0xCC0000 && target_formats(Target::Shadow)[8] == 5);

    // the layout's order, not the shader's
    uint32_t strides[16];
    const auto fs = fetch_shader(c.programs[c.draws[0].vs], strides);
    assert(fs.size() == 48 && fmt::be32(&fs[4]) == 2);
    assert(fmt::be32(&fs[16]) == 0x03000001 && fmt::be32(&fs[24]) == 0x813);
    assert(fmt::be32(&fs[32]) == 0x03010900 && fmt::be32(&fs[40]) == 0x10813);
    assert(strides[0] == 16 && strides[9] == 176 && strides[8] == 0);
    assert(fetch_shader(c.programs[c.draws[2].vs], strides).empty());  // an attribute the library doesn't have
    const auto units = samplers(c.programs[c.draws[0].vs]);
    assert(units.size() == 1 && units[0].unit == 5 && texture_dim(units[0].type) == 5);

    // from files: a set by itself (compressed) and inside a pack
    namespace fs_ = std::filesystem;
    const fs_::path dir = fs_::temp_directory_path() / "effect_shaders_test";
    fs_::remove_all(dir);
    fs_::create_directories(dir / "Effect");
    auto save = [](const fs_::path& p, const Bytes& b) { std::ofstream(p, std::ios::binary).write((const char*)b.data(), std::streamsize(b.size())); };
    const Bytes packed = fmt::yaz0_encode(set.data(), set.size(), 0);
    save(dir / "Effect" / "A.sesetlist", packed);
    Bytes pack;
    assert(fmt::sarc_write({{"Effect/B.sesetlist", packed.data(), packed.size(), 4}, {"Model/C.sbfres", packed.data(), packed.size(), 4}}, 0x65, pack));
    save(dir / "D.pack", pack);
    save(dir / "E.txt", set);
    const Collection files = collect({dir.string(), (dir / "missing").string()});
    assert(files.files == 2 && files.sets == 2 && files.unreadable == 0 && files.programs.size() == 5 && files.draws.size() == 5);
    fs_::remove_all(dir);

    // damaged data: a heap copy of the exact size, so an address sanitizer build sees any overrun
    auto damaged = [](const Bytes& b) {
        Collection d;
        read_set(b.data(), b.size(), d);
        for (const Program& p : d.programs) {
            uint32_t s[16];
            if (p.vertex) fetch_shader(p, s);
            samplers(p);
        }
    };
    for (size_t n = 0; n < set.size(); n += n < 0x60 ? 1 : 13) damaged(Bytes(set.begin(), set.begin() + n));
    for (size_t i = 0; i < set.size(); i++) {
        if (i > 0x80 && i < set.size() - 0x900 && i % 7) continue;
        Bytes b = set;
        b[i] = 0xFF;
        damaged(b);
    }
    puts("effect_shaders tests passed");
}
