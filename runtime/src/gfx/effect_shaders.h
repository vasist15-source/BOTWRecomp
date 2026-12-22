#pragma once
// The game's particle effect shaders, read from the player's own game files so they can be compiled before
// they are first drawn (wwhd --prepare-shaders: the installer's "Prepare effect shaders" step).
//
// Every effect set (EFTB, content/Effect/*.sesetlist and the ones inside .pack and .sbeventpack archives)
// carries its own GX2 programs: a GFX2 block with all its vertex shaders, then all its pixel shaders. An
// emitter (EMTR) names the vertex shader it uses and up to three pixel shaders, one per pass, and its draw
// path and blending. With the effect library's fixed vertex layout, that decides the whole Metal shader and
// pipeline: of 823 shader pairs recorded in play 822 are named here, and 917 of 920 vertex layouts come out
// word for word (2026-12-22). Materials (.sbfsha) are not read: they hold far more programs than the game
// ever draws, and nothing in them says which.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gfx::effects {

struct Program {
    bool vertex = false;
    std::vector<uint8_t> header;  // GX2VertexShader / GX2PixelShader, big-endian, file pointers
    std::vector<uint8_t> code;    // microcode
};
enum class Target : uint8_t {
    Scene,      // the lit scene, 11-11-10 float
    SceneHalf,  // the half-resolution effect buffer, 16-bit float with alpha
    GBuffer,    // opaque particles: the G-buffer
    GBufferAll, // the same with the third target's write mask set
    Shadow,     // depth only
};
struct Draw {
    uint32_t vs = 0, ps = 0;  // into Collection::programs
    Target target = Target::Scene;
    // the emitter's render state
    uint8_t blend = 0;        // 0 normal, 1 add, 3 screen, 4 multiply
    bool blending = true, depthTest = true;
    uint8_t alphaTest = 0xC;  // SX_ALPHA_TEST_CONTROL: function, bit 3 on
};
struct Collection {
    std::vector<Program> programs;  // distinct
    std::vector<Draw> draws;        // distinct
    size_t files = 0, sets = 0, unreadable = 0;
};

// one decompressed effect set; false if it is not one or is damaged (what was read before that is kept)
bool read_set(const uint8_t* d, size_t n, Collection& out);
// every effect set under the content folders (a title's content/ each), several threads
Collection collect(const std::vector<std::string>& contentDirs);

// ---- what a program's header declares
struct Attribute { std::string name; uint32_t location = 0; };
struct Sampler { uint32_t type = 0, unit = 0; };  // GX2 sampler variable type
std::vector<Attribute> attributes(const Program& vs);
std::vector<Sampler> samplers(const Program& p);
// SQ_TEX_RESOURCE_WORD0 dimension of a sampler variable type
uint32_t texture_dim(uint32_t samplerType);

// The fetch shader GX2InitFetchShaderEx writes for an effect vertex shader (gx2_resources.cpp's own format,
// big-endian) and the stride of each buffer; empty if the program has an attribute the effect library's
// layout does not name.
std::vector<uint8_t> fetch_shader(const Program& vs, uint32_t strides[16]);

struct Blend { uint32_t blend0, colorControl, targetMask; };
Blend blend_state(const Draw& d);
// GX2 surface formats of the targets, color[8] then depth, as TargetFormats (metal_draw.mm)
const uint32_t* target_formats(Target target);

}  // namespace gfx::effects
