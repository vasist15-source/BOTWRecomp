#include <array>
#include <map>
#include <thread>
#include <deque>
#include "aspect.h"
#include "aspect_panes.h"
#include "renderer.h"
#include <chrono>
extern "C" uint64_t g_shader_state_gen;  // gx2_core.cpp: bumped by shader-relevant register changes
extern "C" uint64_t g_shader_gen_stage[2];  // gx2_core.cpp: the same per stage ([0] vertex, [1] pixel)
// Draw calls: shader translation (via the vendored decompiler), pipelines,
// resource binding and primitive submission. Binding conventions follow the
// MSL the decompiler emits (as used by Cemu's Metal renderer).
#include "Cafe/HW/Latte/Core/FetchShader.h"
#include "Cafe/HW/Latte/Core/LatteCachedFBO.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/ISA/LatteReg.h"
#include "Cafe/HW/Latte/ISA/RegDefines.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompiler.h"
#include "Cafe/HW/Latte/Renderer/Metal/LatteToMtl.h"
#include "graphic_pack_hash.h"
#include "gfx/shader_linkage.h"
#include "mods/graphic_packs.h"
#include "gfx/sampler_lod_bias.h"
#include "mods/distance.h"
#include "gx2/gx2.h"
#include "render_prof.h"
#include "gx2/gx2_cmd.h"
#include "write_watch.h"
#include "same_bytes.h"
#include "gfx/upload_pool.h"
#include "platform/host.h"
#include "metal.h"
#include "runtime.h"
#include "util/helpers/StringBuf.h"
#include <compression.h>

#include <condition_variable>
#include <unordered_set>
#include <mutex>
#include <set>
#include <cstdarg>
#include <ctime>
#include <libproc.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>


LatteDecompilerShader* FinishDecompiledShader(LatteDecompilerOutput_t& decompilerOutput);
Latte::E_GX2SURFFMT LatteTexture_ReconstructGX2Format(const Latte::LATTE_SQ_TEX_RESOURCE_WORD1_N& texUnitWord1,
                                                      const Latte::LATTE_SQ_TEX_RESOURCE_WORD4_N& texUnitWord4);
LatteFetchShader* LatteShaderRecompiler_createFetchShader(LatteFetchShader::CacheHash fsHash, uint32* contextRegister,
                                                           uint32* fsProgramCode, uint32 fsProgramSize);

using namespace Latte;

namespace gfx {
// Render-thread lookasides (WWHD_LOOKASIDE=0: off; WWHD_LOOKASIDE_AB=1 alternates, [lookaside-ab]): shader
// lookups by each stage's own generation, the last draw's pipeline and depth-stencil state kept by their
// inputs, and texture views dropped only for the surfaces freed (not all of them) at a frame's end.
static bool g_lookaside = [] { const char* e = getenv("WWHD_LOOKASIDE"); return !e || strcmp(e, "0") != 0; }();
bool lookaside_on() { return g_lookaside; }
void lookaside_set(bool on) { g_lookaside = on; }
static LookasideCounts g_lookaside_counts{};
LookasideCounts lookaside_counts() { return g_lookaside_counts; }

static float bitsf_(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

// debug: WWHD_LOG_FRAME=n or n-m logs every draw of those frames
static uint64_t g_log_frame = ~0ull, g_log_frame_end = 0;
static bool g_log_init = [] {
    if (const char* e = getenv("WWHD_LOG_FRAME")) {
        g_log_frame = strtoull(e, (char**)&e, 10);
        g_log_frame_end = *e == '-' ? strtoull(e + 1, nullptr, 10) : g_log_frame;
    }
    return true;
}();
// F12 capture: the next frame's draw log goes to captures/<time>/draws.log and every
// full-screen pass (post-processing / deferred lighting) has its target dumped there
static std::atomic<bool> g_capture_requested{false};
static uint64_t g_capture_frame = ~0ull;
static std::string g_capture_dir;
static FILE* g_capture_log = nullptr;
void request_capture() { g_capture_requested = true; }
static bool capturing() { return R.frame == g_capture_frame; }
bool log_this_frame() { return capturing() || (R.frame >= g_log_frame && R.frame <= g_log_frame_end); }
// colour probe (F12 capture): raw texel of one surface at one point after each event that writes it
// the probe's surface and point: WWHD_PROBE_ADDR / WWHD_PROBE_XY, overridden while the game runs by
// captures/probe.txt ("<addr hex> <x> <y>", x and y fractions of the surface), read once per captured frame
static uint32_t g_probe_addr = getenv("WWHD_PROBE_ADDR") ? (uint32_t)strtoul(getenv("WWHD_PROBE_ADDR"), nullptr, 16) : 0xF45C6000u;
static float g_probe_fx = 0.5f, g_probe_fy = 0.5f;
static void probe_reload() {
    static uint64_t frame = ~0ull;
    if (frame == R.frame) return;
    frame = R.frame;
    static const bool parsed = [] { if (const char* e = getenv("WWHD_PROBE_XY")) sscanf(e, "%f,%f", &g_probe_fx, &g_probe_fy); return true; }();
    (void)parsed;
    if (FILE* f = fopen("captures/probe.txt", "r")) {
        unsigned a;
        float x, y;
        if (fscanf(f, "%x %f %f", &a, &x, &y) == 3) g_probe_addr = a, g_probe_fx = x, g_probe_fy = y;
        fclose(f);
    }
}
uint32_t probe_addr() {
    if (capturing()) probe_reload();
    return g_probe_addr;
}
bool probe_capturing() { return capturing(); }
void probe_surface(Surface* s, uint32_t slice, uint32_t mip, const char* what);
struct ProbeRead { Surface* s; uint32_t slice, mip; std::string what; };
static std::vector<ProbeRead> g_probe_reads;  // textures read by the current draw (probed after it)
void probe_surface(Surface* s, uint32_t slice, uint32_t mip, const char* what) {
    if (!capturing() || !s || !s->tex || s->tex.isFramebufferOnly || s->fmt.compressed || s->fmt.depth) return;
    probe_reload();
    const float fx = g_probe_fx, fy = g_probe_fy;
    static id<MTLBuffer> buf = nil;
    static uint32_t slot = 0;
    static uint64_t frame = ~0ull;
    if (!buf) buf = [R.device newBufferWithLength:4096 * 16 options:MTLResourceStorageModeShared];
    if (frame != R.frame) { frame = R.frame; slot = 0; }
    if (slot >= 4096) return;
    const NSUInteger w = std::max<NSUInteger>(s->tex.width >> mip, 1), h = std::max<NSUInteger>(s->tex.height >> mip, 1);
    const NSUInteger x = std::min<NSUInteger>((NSUInteger)(fx * w), w - 1), y = std::min<NSUInteger>((NSUInteger)(fy * h), h - 1);
    const uint32_t bpp = s->fmt.hostBytesPerBlock, off = slot++ * 16;
    if (bpp > 16) return;
    end_encoder();
    id<MTLBlitCommandEncoder> b = [command_buffer() blitCommandEncoder];
    const bool s3 = s->tex.textureType == MTLTextureType3D;
    [b copyFromTexture:s->tex sourceSlice:s3 ? 0 : slice sourceLevel:mip sourceOrigin:MTLOriginMake(x, y, s3 ? slice : 0)
            sourceSize:MTLSizeMake(1, 1, 1) toBuffer:buf destinationOffset:off destinationBytesPerRow:16 destinationBytesPerImage:16];
    [b endEncoding];
    char meta[300];
    snprintf(meta, sizeof meta, "%s | %08X %ux%u f%X pixel %lu (tex %lux%lu) at %lu,%lu", what, s->addr, s->width, s->height, s->format,
             (unsigned long)s->tex.pixelFormat, (unsigned long)s->tex.width, (unsigned long)s->tex.height, (unsigned long)x, (unsigned long)y);
    std::string m = meta, file = g_capture_dir + "/colorprobe.log";
    id<MTLBuffer> pb = buf;
    [command_buffer() addCompletedHandler:^(id<MTLCommandBuffer>) {
        const uint8_t* p = (const uint8_t*)pb.contents + off;
        char hex[40] = {};
        for (uint32_t i = 0; i < bpp; i++) snprintf(hex + i * 2, 3, "%02X", p[i]);
        if (FILE* f = fopen(file.c_str(), "a")) { fprintf(f, "%s = %s\n", m.c_str(), hex); fclose(f); }
    }];
}
static void dlog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void dlog(const char* fmt, ...) {
    char line[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (capturing() && g_capture_log) fprintf(g_capture_log, "%s\n", line);
    else LOG("%s", line);
}
#define DLOG(...) do { if (log_this_frame()) dlog(__VA_ARGS__); } while (0)

// called from swap() after R.frame advanced; returns the capture directory when this frame is captured
const char* capture_begin_frame() {
    if (g_capture_log) { fclose(g_capture_log); g_capture_log = nullptr; }
    static uint64_t envFrame = getenv("WWHD_CAPTURE") ? strtoull(getenv("WWHD_CAPTURE"), nullptr, 10) : ~0ull;  // scripted F12
    if (!g_capture_requested.exchange(false) && R.frame != envFrame) return nullptr;
    char dir[64];
    time_t t = time(nullptr);
    strftime(dir, sizeof dir, "captures/%Y%m%d-%H%M%S", localtime(&t));
    mkdir("captures", 0755);
    mkdir(dir, 0755);
    g_capture_dir = dir;
    g_capture_frame = R.frame;
    g_capture_log = fopen((g_capture_dir + "/draws.log").c_str(), "w");
    LOG("[gfx] capturing frame %llu to %s", (unsigned long long)R.frame, dir);
    return g_capture_dir.c_str();
}

// F12 capture: every slice and level of the GPU-made textures that vertex shaders and array-reading
// passes sample (terrain and grass maps), as raw texels with per-channel statistics, written at the
// end of the captured frame: <dir>/full_<addr>_f<fmt>_s<slice>_m<mip>_<w>x<h>_pf<pixel>.raw
struct FullDump {
    id<MTLTexture> tex;
    uint32_t addr, format, bpp;
};
static std::vector<FullDump> g_full_dumps;
static void capture_full(Surface* s) {
    if (!s || !s->tex || s->fmt.compressed || s->fmt.depth) return;
    for (auto& d : g_full_dumps)
        if (d.tex == s->tex) return;
    if (g_full_dumps.size() >= 48 || s->tex.width * s->tex.height > 2048u * 2048u) return;
    g_full_dumps.push_back({s->tex, s->addr, s->format, s->fmt.hostBytesPerBlock});
}
static void dump_full_now(const FullDump& d, const std::string& prefix);
void capture_flush_full_dumps() {
    if (g_full_dumps.empty()) return;
    for (auto& d : g_full_dumps) dump_full_now(d, g_capture_dir + "/full_");
    LOG("[capture] %zu GPU textures dumped in full (all slices and levels)", g_full_dumps.size());
    g_full_dumps.clear();
}
// raw texels of every slice and level as they are now (blits queued on the frame's command buffer)
static void dump_full_now(const FullDump& d, const std::string& prefix) {
    {
        id<MTLTexture> t = d.tex;
        const bool is3D = t.textureType == MTLTextureType3D;
        const NSUInteger layers = is3D ? 1 : t.arrayLength * (t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray ? 6 : 1);
        const NSUInteger bpp = d.bpp;
        if (!bpp) { LOG("[capture] %08X: pixel format %lu not dumped", d.addr, (unsigned long)t.pixelFormat); return; }
        for (NSUInteger m = 0; m < t.mipmapLevelCount && m < 6; m++)
            for (NSUInteger sl = 0; sl < layers && sl < 16; sl++) {
                const NSUInteger w = std::max<NSUInteger>(t.width >> m, 1), h = std::max<NSUInteger>(t.height >> m, 1);
                const NSUInteger row = w * bpp, size = row * h;
                id<MTLBuffer> b = [R.device newBufferWithLength:size options:MTLResourceStorageModeShared];
                id<MTLBlitCommandEncoder> blit = [command_buffer() blitCommandEncoder];
                [blit copyFromTexture:t sourceSlice:sl sourceLevel:m sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                             toBuffer:b destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:size];
                [blit endEncoding];
                char name[256];
                snprintf(name, sizeof name, "%s%08X_f%X_s%lu_m%lu_%lux%lu_pf%lu.raw", prefix.c_str(), d.addr, d.format, (unsigned long)sl,
                         (unsigned long)m, (unsigned long)w, (unsigned long)h, (unsigned long)t.pixelFormat);
                std::string file = name;
                [command_buffer() addCompletedHandler:^(id<MTLCommandBuffer>) {
                    if (FILE* f = fopen(file.c_str(), "wb")) { fwrite(b.contents, 1, size, f); fclose(f); }
                }];
            }
    }
}

// fast 64-bit hash over 8-byte words (tail handled bytewise)
static uint64_t hash_bytes(const void* data, size_t n, uint64_t h = 0x9E3779B97F4A7C15ull) {
    const uint8_t* p = (const uint8_t*)data;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        h = (h ^ v) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 32;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h ^ (h >> 29);
}

// What a program's first translation showed: the same for every register state, since it comes from
// its instructions (the texture units its fetches name, the parameters its exports write)
struct ProgramUse {
    uint32_t units = 0x3FFFF;  // texture units it samples (all 18 until known)
    uint32_t exports = 0;      // vertex shaders: the parameters it exports (outputParameterMask)
    bool known = false;
};

// shader programs rarely change in place: cache their hash per address, revalidated once per frame
struct ProgramHash {
    uint32_t size;
    uint64_t hash;
    uint64_t frame;
    uint64_t useKey = 0;  // the program `use` was learned for (program_use: skips the locked lookup)
    uint64_t stamp = 0;       // write_watch stamp taken before `hash` was computed (armed)
    uint64_t churnFrame = 0;  // the last time a write to its pages was seen
    uint32_t churn = 0;       // such writes in close succession: from 4 on it is hashed every frame again
    bool armed = false;
    struct ProgramUse use;
};
static std::unordered_map<uint32_t, ProgramHash> g_program_hashes;
static ProgramChecks g_program_checks{};
static ProgramHash* g_program_hash_last = nullptr;  // the entry of the latest program_hash call
// rt_trim_on: the entries of recent programs by address, in front of the map (a lookup there cost a modulo by
// its prime bucket count and a walk of the bucket). Entries are never erased, so a kept pointer stays good.
static uint32_t g_program_memo_addr[1024];
static ProgramHash* g_program_memo[1024];
static uint64_t program_hash(uint32_t addr, uint32_t size) {
    ProgramHash* ep;
    if (rt_trim_on()) {
        const uint32_t slot = ((addr >> 8) * 0x9E3779B1u) >> 22;
        ep = g_program_memo[slot];
        if (!ep || g_program_memo_addr[slot] != addr) {
            ep = &g_program_hashes[addr];
            g_program_memo_addr[slot] = addr;
            g_program_memo[slot] = ep;
        }
    } else {
        ep = &g_program_hashes[addr];
    }
    auto& e = *ep;
    g_program_hash_last = &e;
    if (e.size == size && e.frame == R.frame) return e.hash;
    // Draw trims: a program whose pages were not written since it was hashed still has that hash (write_watch.h, as for
    // textures), so its first use in a frame need not hash its few KB again.
    const bool unwritten = e.armed && e.size == size && !wwatch::written_since(addr, size, e.stamp);
    if (g_draw_trim && unwritten) {
        e.frame = R.frame;
        g_program_checks.unwritten++;
        return e.hash;
    }
    if (g_draw_trim && wwatch::active()) {
        if (e.armed && !unwritten) {
            e.churn = R.frame - e.churnFrame < 600 ? e.churn + 1 : 1;
            e.churnFrame = R.frame;
        } else if (e.churn >= 4 && R.frame - e.churnFrame >= 600) {
            e.churn = 0;
        }
        e.armed = e.churn < 4;  // (pages it shares with data written all the time are not protected over and over)
        if (e.armed) e.stamp = wwatch::arm(addr, size);  // before the hash: a write during it counts
    }
    const uint64_t h = hash_bytes(mem::ptr(addr), size);
    // the off windows of the A/B check the on windows
    static int missed = 0;
    if (!g_draw_trim && unwritten && h != e.hash && missed++ < 20)
        LOG("[gfx] program %08X+%X changed without a write seen: %016llx -> %016llx", addr, size, (unsigned long long)e.hash,
            (unsigned long long)h);
    if (!g_draw_trim && !unwritten) e.armed = false;
    e.size = size;
    e.hash = h;
    e.frame = R.frame;
    g_program_checks.hashed++;
    return h;
}
ProgramChecks program_checks() { return g_program_checks; }
static uint64_t hash_regs(const uint32_t* regs, uint32_t first, uint32_t count, uint64_t h) {
    return hash_bytes(&regs[first], count * 4, h);
}

// ---------------------------------------------------------------- upload pool
// Transient per-draw data (indices, large support buffers, texture staging) comes from 8 MiB shared
// buffers filled front to back (bookkeeping: gfx/upload_pool.h). A chunk serves every command buffer
// committed while it fills, and goes back to the free list once it is full and the last of those has
// completed. Before, each commit retired the chunk it had started: with a commit every 16 draws a chunk
// held a few KiB, and the pool grew to a chunk per command buffer in flight (48 chunks, 495 MiB, in a
// Hateno run). WWHD_POOL_SHARE=0 (and the old half of WWHD_BUFFER_AB=1): each commit retires its chunk.
struct Upload {
    id<MTLBuffer> buf;
    uint32_t offset;
};
using UploadPool = gfx::upool::Pool<id<MTLBuffer>>;
static UploadPool g_pool;
constexpr uint64_t kPoolChunk = 8 << 20;
// what a commit gives back once its command buffer completes (pool_take_used, pool_attach)
struct PoolRetire {
    std::vector<UploadPool::ChunkT*> chunks;
};
uint64_t pool_chunks_made() { return g_pool.chunks_made(); }
uint64_t pool_bytes_made() { return g_pool.bytes_made(); }
static bool pool_share_on() {
    static const bool on = !getenv("WWHD_POOL_SHARE") || atoi(getenv("WWHD_POOL_SHARE")) != 0;
    return on && buffers_share();
}

static Upload reserve(uint32_t size) {
    const UploadPool::Slice s = g_pool.reserve(size, kPoolChunk, [](uint64_t n) {
        return [R.device newBufferWithLength:n options:MTLResourceStorageModeShared];
    });
    rprof::add_upload((size + 255) & ~255u);
    return {s.chunk->buf, (uint32_t)s.offset};
}
id<MTLBuffer> g_debug_values = nil;
static Upload upload(const void* data, uint32_t size) {
    Upload u = reserve(size);
    memcpy((uint8_t*)u.buf.contents + u.offset, data, size);
    return u;
}
// staging space the caller fills itself (texture uploads decode straight into it); recycled with the
// command buffer like upload()'s
id<MTLBuffer> upload_reserve(uint32_t size, uint32_t* offset, uint8_t** ptr) {
    Upload u = reserve(size);
    *offset = u.offset;
    *ptr = (uint8_t*)u.buf.contents + u.offset;
    return u.buf;
}

// Chunks written since the last commit, taken at a commit in submission order (render thread): they are
// given back when the committed command buffer completes (pool_attach, on whichever thread commits it).
// nullptr: nothing to give back.
PoolRetire* pool_take_used() {
    static std::vector<UploadPool::ChunkT*> chunks;  // render thread
    chunks.clear();
    g_pool.take_used(pool_share_on(), chunks);
    if (chunks.empty()) return nullptr;
    auto* r = new PoolRetire();
    r->chunks.swap(chunks);
    return r;
}
static void pool_give_back(PoolRetire* r) {
    g_pool.give_back(r->chunks);
    delete r;
}
// cmd nil: nothing that reads them was encoded, they are given back now
void pool_attach(id<MTLCommandBuffer> cmd, PoolRetire* r) {
    if (!r) return;
    if (!cmd) {
        pool_give_back(r);
        return;
    }
    [cmd addCompletedHandler:^(id<MTLCommandBuffer>) { pool_give_back(r); }];
}
// called before a command buffer commits: what was used so far is given back when it completes
void pool_retire(id<MTLCommandBuffer> cmd) { pool_attach(cmd, pool_take_used()); }

// ---------------------------------------------------------------- fetch shaders
// A fetch shader is named by its program and the strides of the vertex buffers its attributes read.
// Those strides decide between vertex-descriptor fetch and manual fetch in the shader, and are
// written into a manual fetch and into the pipeline's vertex descriptor; nothing reads the strides
// of the other buffer slots, which keep whatever an earlier draw bound there. The key used to hash
// all 16, so every stale combination made a new fetch shader, and with it a new translation of the
// vertex shader (its key holds the fetch shader's) and new pipelines. One player's BotW cache
// (2026-11-08), counted with `wwhd --shader-cache-report` under both keys: 502 fetch programs were
// 17,308 fetch shaders (now 558), 1,376 vertex programs 54,812 translations (now 2,921), and the
// queue built at every launch 95,982 pipelines (now 5,987). WWHD_WIDE_FETCH_KEYS=1: all 16 strides,
// as before. Caches written before name shaders and pipelines by the wide key: replays map it too
// (fetch_wide_key, map_old_names) and the first replay rewrites the file under the new names.
struct FetchShaderEntry {
    LatteFetchShader* fs;
    uint64_t key;  // the fetch shader's own key (an entry found under a wide key names it)
};
static std::unordered_map<uint64_t, FetchShaderEntry> g_fetch;
// per fetch program: the buffers its attributes read, and its latest fetch shader (most draws of a
// program ask for the same one: no second lookup)
struct FetchProgram {
    uint32_t buffers = 0;  // bit per vertex buffer
    bool known = false;
    uint64_t lastKey = 0;
    LatteFetchShader* last = nullptr;
};
static std::unordered_map<uint64_t, FetchProgram> g_fetch_programs;
static bool wide_fetch_keys() {
    static const bool on = [] { const char* e = getenv("WWHD_WIDE_FETCH_KEYS"); return e && *e && strcmp(e, "0"); }();
    return on;
}
static uint32_t vertex_stride(const uint32_t* regs, uint32_t buffer) {
    return (regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + buffer * 7 + 2] >> 11) & 0xFFFF;
}
// (a buffer outside the mask counts as stride 0: a key over all 16 whose other strides are 0 is the same fetch shader)
static uint64_t fetch_key(uint64_t programHash, const uint32_t* regs, uint32_t buffers) {
    uint64_t h = programHash;
    for (uint32_t b = 0; b < 16; b++) h = (h ^ (buffers & (1u << b) ? vertex_stride(regs, b) : 0)) * 1099511628211ull;
    return h;
}
static uint32_t fetch_buffers(const LatteFetchShader* fs) {
    uint32_t m = 0;
    for (auto& g : fs->bufferGroups)
        if (g.attributeBufferIndex < 16) m |= 1u << g.attributeBufferIndex;
    return m;
}
static bool fetch_program(const uint32_t* regs, uint32_t* prog, uint32_t* size, bool* ours) {
    *prog = regs[mmSQ_PGM_START_FS] << 8;
    if (!*prog) return false;
    // either our compact encoding (from GX2InitFetchShaderEx) or real fetch shader microcode shipped with the game
    *ours = ld32(*prog) == 0x57574653;
    *size = *ours ? 16 + ld32(*prog + 4) * 16 : regs[mmSQ_PGM_START_FS + 1] << 3;
    return *size <= 0x1000;
}
// the key over all 16 strides of these registers' fetch shader: its name in caches written before
static uint64_t fetch_wide_key(const uint32_t* regs) {
    uint32_t prog, size;
    bool ours;
    return fetch_program(regs, &prog, &size, &ours) ? fetch_key(hash_bytes(mem::ptr(prog), size), regs, 0xFFFF) : 0;
}

static LatteFetchShader* get_fetch_shader(const uint32_t* regs, uint64_t* keyOut) {
    uint32_t prog, size;
    bool ours;
    if (!fetch_program(regs, &prog, &size, &ours)) return nullptr;
    // hashed every draw: games rebuild fetch shaders in place within a frame (a per-frame cache gave
    // grass a stale vertex layout: flattened blades)
    const uint64_t ph = hash_bytes(mem::ptr(prog), size);
    FetchProgram& fp = g_fetch_programs[ph];
    // until the program's first parse shows its buffers (or when it failed to parse): all 16
    const uint32_t buffers = fp.known && !wide_fetch_keys() ? fp.buffers : 0xFFFF;
    uint64_t h = fetch_key(ph, regs, buffers);
    if (fp.last && fp.lastKey == h) {
        *keyOut = h;
        return fp.last;
    }
    auto it = g_fetch.find(h);
    if (it != g_fetch.end()) {
        *keyOut = it->second.key;
        if (it->second.fs) { fp.lastKey = h; fp.last = it->second.fs; }
        return it->second.fs;
    }
    LatteFetchShader* fs = ours ? gx2::build_fetch_shader(prog)
                                : LatteShaderRecompiler_createFetchShader(h, (uint32*)regs, (uint32*)mem::ptr(prog), size);
    if (fs && ours) {
        for (auto& g : fs->bufferGroups) {
            uint32_t stride = vertex_stride(regs, g.attributeBufferIndex);
            if (stride % 4) fs->mtlFetchVertexManually = true;
            for (sint32 i = 0; i < g.attribCount; i++)
                if (g.attrib[i].offset + GetMtlVertexFormatSize(g.attrib[i].format) > stride) fs->mtlFetchVertexManually = true;
        }
    }
    if (fs && !fp.known) {
        // the program's first parse: its buffers, and with them this fetch shader's key
        fp.buffers = fetch_buffers(fs);
        fp.known = true;
        if (!wide_fetch_keys()) {
            h = fetch_key(ph, regs, fp.buffers);
            auto known = g_fetch.find(h);  // (only if an earlier parse of the program failed)
            if (known != g_fetch.end() && known->second.fs) {
                *keyOut = known->second.key;
                return known->second.fs;
            }
        }
    }
    g_fetch[h] = {fs, h};
    if (fs) { fp.lastKey = h; fp.last = fs; }
    *keyOut = h;
    return fs;
}

// ---------------------------------------------------------------- shaders
// Shaders and pipelines compile in the background (WWHD_SYNC_SHADERS=1 waits instead); draws that
// need one still compiling are skipped for those frames rather than stalling the game.
static const bool g_sync_shaders = getenv("WWHD_SYNC_SHADERS") != nullptr;

// Metal 4's shader compiler (macOS 26+) builds the MSL libraries: an MTL4Compiler of our own, whose
// libraries (plain MTLLibrary objects) feed the same pipeline descriptors and command encoders as
// before. Pipelines are still made by the device: MTL4Compiler's pipeline descriptors are the
// Metal 4 command model's (argument tables), which this renderer does not use.
// WWHD_MTL4_COMPILER=0 compiles with the device as before. A library the Metal 4 compiler fails on is
// tried again with the device before it counts as a failed compile.
static id mtl4_compiler() {  // id<MTL4Compiler>, or nil
    static id c = []() -> id {
        const char* e = getenv("WWHD_MTL4_COMPILER");
        if (e && !strcmp(e, "0")) return nil;
        if (@available(macOS 26.0, *)) {
            MTL4CompilerDescriptor* d = [NEWER_CLASS(MTL4CompilerDescriptor) new];
            d.label = @"translated shaders";
            NSError* err = nil;
            id<MTL4Compiler> comp = [R.device newCompilerWithDescriptor:d error:&err];
            LOG("[gfx] shader libraries: %s", comp ? "Metal 4 compiler (MTL4Compiler)" : "device (no Metal 4 compiler)");
            if (!comp && err) LOG("[gfx] MTL4Compiler: %s", err.localizedDescription.UTF8String);
            return comp;
        }
        return nil;
    }();
    return c;
}
enum CompileState { CS_PENDING, CS_READY, CS_FAILED, CS_DEFERRED };  // deferred: translated from the cache, not compiled yet

// Metal's completion handlers publish results through compile_done, which wakes the render thread
// if it's blocked in wait_compiled
static std::mutex g_compile_mu;
static std::condition_variable g_compile_cv;
static void compile_done(std::atomic<int>& st, int v) {
    {
        std::lock_guard<std::mutex> lk(g_compile_mu);
        st.store(v, std::memory_order_release);
    }
    g_compile_cv.notify_all();
}

struct Shader {
    uint64_t key = 0;
    LatteDecompilerShader* dec = nullptr;
    id<MTLFunction> fn = nil;                 // valid once state == CS_READY
    std::atomic<int> state{CS_PENDING};
    std::atomic<int> tstate{CS_READY};        // translation: CS_PENDING while a worker translates it
    int attempts = 0;                         // Metal compiles started (render thread)
    uint64_t retryFrame = 0;                  // a failed compile is retried from this frame on (0: not scheduled)
    bool noPosition = false;                  // vertex shader built with rasterization off (decompiler rule): no position output
    std::vector<uint8_t> packed;              // a deferred compile's MSL, LZ4 (pack_source); empty: none
    uint32_t packedLen = 0;                   // its length unpacked
};

// A Metal compile or pipeline build can fail for reasons that have nothing to do with the source:
// the compiler service (MTLCompilerService) being interrupted or out of memory, which is more likely
// during the startup burst of cache replay and background builds. A failure used to be final for
// the whole session, so one unlucky compile could drop a pass for good (issue #47: the ambient
// occlusion pass missing left every shadowed area black until the next launch). Failed compiles are
// retried a few times on later frames (backoff kRetryFrames * attempts); translation errors (no
// MSL at all) still fail at once.
// test aid: WWHD_TEST_FAIL_COMPILES=n fails the first n attempts of every shader and pipeline compile
constexpr int kCompileAttempts = 4;
constexpr uint64_t kRetryFrames = 30;
static const int g_test_fail_compiles = getenv("WWHD_TEST_FAIL_COMPILES") ? atoi(getenv("WWHD_TEST_FAIL_COMPILES")) : 0;

// render thread: true when a failed compile with attempts left is due for its retry (schedules the
// retry on the first call after the failure)
// (now: retry at once, for a draw that must not be skipped; see wait_compiled)
template <class T>
static bool retry_due(T* x, bool now = false) {
    if (x->attempts >= kCompileAttempts) return false;
    if (now) { x->retryFrame = 0; return true; }
    if (!x->retryFrame) {
        x->retryFrame = R.frame + kRetryFrames * (uint64_t)x->attempts;
        return false;
    }
    if (R.frame < x->retryFrame) return false;
    x->retryFrame = 0;
    return true;
}
static std::unordered_map<uint64_t, Shader*> g_shaders;
// Metal compiles (shaders and pipelines) started and not finished yet; background work holds back while it's high
static std::atomic<int> g_compiles_in_flight{0};
// time spent per stage, reported with the skip statistics
static double g_t_decompile, g_t_msl, g_t_pipeline;
static double now_ms() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

static void report_compile_error(const char* src, uint64_t key, NSError* err, int attempt, bool libraryBuilt) {
    const char* why = libraryBuilt ? "entry point missing" : err ? err.localizedDescription.UTF8String : "no error given";
    LOG("[gfx] shader %016llx failed to compile (attempt %d of %d%s): %s", (unsigned long long)key, attempt, kCompileAttempts,
        attempt < kCompileAttempts ? ", will retry" : "", why ? why : "?");
    static std::atomic<int> dumped{0};
    if (dumped++ < 3) {
        FILE* f = fopen([NSString stringWithFormat:@"failed_shader_%016llx.metal", (unsigned long long)key].UTF8String, "w");
        if (f) { fputs(src, f); fclose(f); }
    }
}

// Latte addresses texels in fixed point (1/256 texel); Apple GPUs use full float precision. A point
// sample placed exactly on a texel boundary (e.g. the game's 2:1 depth downsample) then picks a
// neighbour depending on interpolation noise, which shows up as streaks in ambient occlusion.
// Snapping 2D float-texture coordinates to the 1/256 grid makes those picks consistent again.
// A Wind Waker HD fix (its AO); not in Cemu, so off for BotW: WWHD_UV_SNAP=1 turns it on.
static std::string snap_texcoords(const char* src) {
    static const bool off = !getenv("WWHD_UV_SNAP") || !strcmp(getenv("WWHD_UV_SNAP"), "0");
    std::string s = src;
    if (off) return s;
    // one pass each over the declarations and the sample calls (this runs on the render thread for
    // every compile); the output is byte-identical to wrapping each texture slot in turn, which keeps
    // the system Metal cache (keyed by source) valid
    static const char kDecl[] = "texture2d<float> tex", kCall[] = ".sample(samplr";
    uint32_t is2d = 0;
    for (size_t p = s.find(kDecl); p != std::string::npos; p = s.find(kDecl, p + 1)) {
        char* end;
        long t = strtol(s.c_str() + p + strlen(kDecl), &end, 10);
        if (end != s.c_str() + p + strlen(kDecl) && t >= 0 && t < 32 && !strncmp(end, " [[", 3)) is2d |= 1u << t;
    }
    if (!is2d) return s;
    // insertion points in the original text: "wwhd_snap(texN, " before float2(, ")" after its close
    std::vector<std::pair<size_t, int>> ins;  // (position, slot), slot < 0: closing paren
    uint32_t broken = 0;
    for (size_t p = s.find(kCall); p != std::string::npos; p = s.find(kCall, p + 1)) {
        size_t d = p;
        while (d > 0 && isdigit((unsigned char)s[d - 1])) d--;
        if (d == p || d < 3 || s.compare(d - 3, 3, "tex")) continue;
        int t = atoi(s.c_str() + d);
        if (t >= 32 || !(is2d >> t & 1) || (broken >> t & 1)) continue;
        char call[32];
        int n = snprintf(call, sizeof call, "%d.sample(samplr%d, float2(", t, t);
        if (s.compare(d, n, call)) continue;
        size_t arg = d + n - 7, e = arg + 6;
        for (int depth = 0; e < s.size(); e++) {
            if (s[e] == '(') depth++;
            else if (s[e] == ')' && --depth == 0) break;
        }
        if (e >= s.size()) { broken |= 1u << t; continue; }
        ins.push_back({arg, t});
        ins.push_back({e + 1, -1});
    }
    if (ins.empty()) return s;
    std::stable_sort(ins.begin(), ins.end(), [](auto& x, auto& y) { return x.first < y.first || (x.first == y.first && x.second < y.second); });
    std::string out =
        "#include <metal_stdlib>\nusing namespace metal;\n"
        "static inline float2 wwhd_snap(texture2d<float> t, float2 uv) {\n"
        "    float2 sz = float2(t.get_width(), t.get_height()) * 256.0;\n"
        "    return rint(uv * sz) / sz;\n}\n";
    out.reserve(out.size() + s.size() + ins.size() * 16);
    size_t at = 0;
    for (auto& [pos, t] : ins) {
        out.append(s, at, pos - at);
        at = pos;
        if (t < 0) out += ')';
        else out += "wwhd_snap(tex" + std::to_string(t) + ", ";
    }
    out.append(s, at, std::string::npos);
    return out;
}

// a compiled shader's MSL is only needed again to retry a failed compile: free it (tens of KB each,
// tens of thousands of shaders). WWHD_KEEP_MSL=1 keeps it (debug dumps of every shader's source).
static void release_source(Shader* sh) {
    static const bool keep = getenv("WWHD_KEEP_MSL") != nullptr;
    if (keep || !sh->dec || !sh->dec->strBuf_shaderSource) return;
    StringBuf* src = sh->dec->strBuf_shaderSource;
    sh->dec->strBuf_shaderSource = nullptr;
    delete src;
}

// A shader replayed from the shader cache at startup waits (CS_DEFERRED) until the background warm-up or its first
// draw compiles it. Meanwhile its MSL (5-25 KB) is the only copy of its translation; thousands of them waiting
// as text, freed one by one as they compile, leave holes all over the heap that macOS does not hand back. So a
// waiting text is LZ4-packed (several times smaller) and unpacked for its compile. From upstream WWHD #503
// (43433c90). WWHD_KEEP_MSL=1 keeps the text as is.
static void pack_source(Shader* s) {
    static const bool keep = getenv("WWHD_KEEP_MSL") != nullptr;
    if (keep || !s->dec || !s->dec->strBuf_shaderSource) return;
    const char* src = s->dec->strBuf_shaderSource->c_str();
    const size_t n = strlen(src);
    thread_local std::vector<uint8_t> scratch;
    scratch.resize(n + 64);
    const size_t m = compression_encode_buffer(scratch.data(), scratch.size(), (const uint8_t*)src, n, nullptr, COMPRESSION_LZ4);
    if (!m || m >= n) return;  // kept as text
    s->packed.assign(scratch.begin(), scratch.begin() + m);
    s->packedLen = uint32_t(n);
    delete s->dec->strBuf_shaderSource;
    s->dec->strBuf_shaderSource = nullptr;
}
// the MSL to compile: the text, else the packed text unpacked into a text again (a failed compile's retry and the
// debug paths read dec->strBuf_shaderSource); false if neither is there
static bool unpack_source(Shader* s) {
    if (!s->dec) return false;
    if (s->dec->strBuf_shaderSource) return true;
    if (s->packed.empty()) return false;
    std::string t(s->packedLen, '\0');
    const bool ok = compression_decode_buffer((uint8_t*)t.data(), t.size(), s->packed.data(), s->packed.size(), nullptr, COMPRESSION_LZ4) == t.size();
    std::vector<uint8_t>().swap(s->packed);
    if (!ok) return false;
    auto* buf = new StringBuf(t.size() + 1);
    buf->add(std::string_view(t));
    s->dec->strBuf_shaderSource = buf;
    return true;
}

static void compile_msl(Shader* sh, const char* rawSrc, uint64_t key) {
    const int attempt = ++sh->attempts;
    const bool injectFailure = attempt <= g_test_fail_compiles;
    MTLCompileOptions* opt = [MTLCompileOptions new];
    // WWHD_MATH_MODE=safe|relaxed|fast (relaxed: reassociation and contraction, Inf/NaN kept)
    static const MTLMathMode mode = [] {
        const char* e = getenv("WWHD_MATH_MODE");
        if (e && !strcmp(e, "relaxed")) return MTLMathModeRelaxed;
        if (e && !strcmp(e, "fast")) return MTLMathModeFast;
        return MTLMathModeSafe;
    }();
    if (@available(macOS 15.0, *)) {
        opt.mathMode = mode;
    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        opt.fastMathEnabled = NO;  // the pre-15 spelling of MTLMathModeSafe
#pragma clang diagnostic pop
    }
    opt.languageVersion = MTLLanguageVersion3_0;
    std::string snapped = snap_texcoords(rawSrc);
    {  // WWHD_MSL_PATCH also here: shaders replayed from the shader cache are compiled without a translation
        static const char* patchFile = getenv("WWHD_MSL_PATCH");
        static const char* patchMatch = getenv("WWHD_MSL_PATCH_MATCH");
        static const bool logged = [] {
            if (patchFile) LOG("[gfx] WWHD_MSL_PATCH=%s match \"%s\"", patchFile, patchMatch ? patchMatch : "(none)");
            return true;
        }();
        (void)logged;
        if (patchFile && snapped.find("col0") != std::string::npos) {  // which shaders read a render target
            size_t at = snapped.find("// shader ");
            LOG("[gfx] patch candidate: %s", at == std::string::npos ? "(no hash line)" : snapped.substr(at, 27).c_str());
            if (patchMatch && snapped.find(patchMatch) != std::string::npos) {  // the live source, before the patch
                std::string out = std::string(patchFile) + ".live";
                if (FILE* f = fopen(out.c_str(), "w")) { fputs(snapped.c_str(), f); fclose(f); }
            }
        }
        if (patchFile && patchMatch && snapped.find(patchMatch) != std::string::npos)
            if (FILE* f = fopen(patchFile, "rb")) {
                std::string patched;
                char buf[65536];
                size_t n;
                while ((n = fread(buf, 1, sizeof buf, f)) > 0) patched.append(buf, n);
                fclose(f);
                if (patched != snapped) LOG("[gfx] shader %016llx: compiled from %s", (unsigned long long)key, patchFile);
                snapped = patched;
            }
    }
    if (const char* dir = getenv("WWHD_MSL_PATCH_DIR")) {
        // debug: <dir>/<first 12 hex digits of the shader hash>.metal replaces that shader (vertex or pixel; the
        // capture's own translation differs in the last digits); the live source is kept as <prefix>.live
        size_t at = snapped.find("// shader ");
        if (at != std::string::npos && snapped.size() >= at + 22) {
            const std::string prefix = snapped.substr(at + 10, 12), base = std::string(dir) + "/" + prefix;
            if (FILE* f = fopen((base + ".metal").c_str(), "rb")) {
                std::string patched;
                char buf[65536];
                size_t n;
                while ((n = fread(buf, 1, sizeof buf, f)) > 0) patched.append(buf, n);
                fclose(f);
                if (FILE* lf = fopen((base + ".live").c_str(), "w")) { fputs(snapped.c_str(), lf); fclose(lf); }
                LOG("[gfx] shader %016llx: compiled from %s.metal", (unsigned long long)key, base.c_str());
                snapped = patched;
            }
        }
    }
    const char* src = snapped.c_str();
    NSString* source = [NSString stringWithUTF8String:src];
    // test aid: WWHD_MSL_NONCE=<text> changes every source so the system Metal cache misses (fresh install).
    // The entry point is renamed too: the GPU-code cache behind pipeline creation is keyed by the compiled
    // function, which a comment doesn't change.
    NSString* entry = @"main0";
    if (const char* nonce = getenv("WWHD_MSL_NONCE")) {
        std::string name = "main0_";
        for (const char* c = nonce; *c; c++) name += isalnum((unsigned char)*c) ? *c : '_';
        entry = [NSString stringWithUTF8String:name.c_str()];
        source = [[NSString stringWithFormat:@"// %s\n%@", nonce, source]
            stringByReplacingOccurrencesOfString:@" main0(" withString:[NSString stringWithFormat:@" %@(", entry]];
    }
    if (g_sync_shaders) {
        NSError* err = nil;
        id<MTLLibrary> lib = nil;
        if (!injectFailure) {
            if (@available(macOS 26.0, *)) {
                if (id<MTL4Compiler> comp = mtl4_compiler()) {
                    MTL4LibraryDescriptor* ld = [NEWER_CLASS(MTL4LibraryDescriptor) new];
                    ld.source = source;
                    ld.options = opt;
                    lib = [comp newLibraryWithDescriptor:ld error:&err];
                }
            }
            if (!lib) lib = [R.device newLibraryWithSource:source options:opt error:&err];
        }
        id<MTLFunction> fn = lib ? [lib newFunctionWithName:entry] : nil;
        if (!fn) { report_compile_error(src, key, err, attempt, lib != nil); sh->state = CS_FAILED; return; }
        sh->fn = fn;
        release_source(sh);
        sh->state = CS_READY;
        return;
    }
    std::string copy = src;
    g_compiles_in_flight++;
    MTLNewLibraryCompletionHandler done = ^(id<MTLLibrary> lib, NSError* err) {
        g_compiles_in_flight--;
        if (injectFailure) lib = nil;
        id<MTLFunction> fn = lib ? [lib newFunctionWithName:entry] : nil;
        if (!fn) { report_compile_error(copy.c_str(), key, err, attempt, lib != nil); compile_done(sh->state, CS_FAILED); return; }
        sh->fn = fn;
        release_source(sh);
        compile_done(sh->state, CS_READY);
    };
    if (@available(macOS 26.0, *)) {
        if (id<MTL4Compiler> comp = mtl4_compiler()) {
            MTL4LibraryDescriptor* ld = [NEWER_CLASS(MTL4LibraryDescriptor) new];
            ld.source = source;
            ld.options = opt;
            [comp newLibraryWithDescriptor:ld completionHandler:^(id<MTLLibrary> lib, NSError* err) {
                if (lib || injectFailure) { done(lib, err); return; }
                // the device's compiler gets its own try before the compile counts as failed
                [R.device newLibraryWithSource:source options:opt completionHandler:done];
            }];
            return;
        }
    }
    [R.device newLibraryWithSource:source options:opt completionHandler:done];
}

// registers that influence how a shader stage is translated (gathered, then hashed in one pass)
// unitMask: the texture units the program samples (all 18 until its first translation is known); units
// it never reads must not change its key, or every stale binding the game leaves behind makes a new
// "shader" (BotW: hundreds of thousands of identical translations)
namespace { extern bool g_cache_replaying, g_cache_report; }  // shader cache (below)
static uint32_t g_key_gather[2][400], g_key_gather_n[2];  // debug copy of the latest gather per stage
static const bool g_key_diff = getenv("WWHD_KEY_DIFF") != nullptr;
static const uint32_t* last_key_words(bool vertex, uint32_t* n) { *n = g_key_gather_n[vertex ? 0 : 1]; return g_key_gather[vertex ? 0 : 1]; }
static uint64_t stage_state_hash(const uint32_t* regs, uint64_t h, uint32_t texBase, uint32_t unitMask = 0x3FFFF,
                                 const LatteFetchShader* fs = nullptr) {
    // most lookups gather the same words as the previous one for this stage (the state generation
    // also moves for registers that don't end up here): gather into the spare buffer and compare
    // instead of rehashing. Render thread only.
    struct Last { uint64_t in = 0, out = 0; uint32_t n = 0, cur = 0; uint32_t buf[2][400]; };
    static Last last[2];
    Last& L = last[texBase == REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS ? 0 : 1];
    uint32_t* buf = L.buf[L.cur ^ 1];
    uint32_t n = 0;
    // Each stage hashes only what its translation reads (checked against the decompiler: the vertex
    // attribute semantics are read for vertex fetch only; render-target, colour-output, depth-export
    // and colour-control state for pixel exports only). The other stage's fields are written as zeros
    // so the layout (and WWHD_KEY_DIFF's labels) stays fixed. Hashing them anyway split every program
    // into one variant per pairing: tens of thousands of extra translations in BotW.
    const bool vs = texBase == REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS;
    auto put = [&](uint32_t first, uint32_t count) { memcpy(&buf[n], &regs[first], count * 4); n += count; };
    auto skip = [&](uint32_t count) { memset(&buf[n], 0, count * 4); n += count; };
    auto putIf = [&](bool keep, uint32_t first, uint32_t count) { if (keep) put(first, count); else skip(count); };
    // vertex fetch: the translator maps each attribute the fetch shader provides to the first semantic
    // table entry holding its semantic; the other entries (stale or repeated) change nothing, and hashing
    // them made a variant per leftover table (the largest source of variants after the linkage fix)
    if (vs && fs) {
        static const LatteFetchShader* wantFs = nullptr;  // fetch shaders live as long as the program
        static bool want[256];
        if (wantFs != fs) {
            memset(want, 0, sizeof want);
            for (auto* groups : {&fs->bufferGroups, &fs->bufferGroupsInvalid})
                for (auto& g : *groups)
                    for (uint32_t i = 0; i < g.attribCount; i++) want[g.attrib[i].semanticId] = true;
            wantFs = fs;
        }
        bool seen[256] = {};
        for (uint32_t f = 0; f < 32; f++) {
            const uint32_t v = regs[mmSQ_VTX_SEMANTIC_0 + f];
            const bool used = v < 256 && want[v] && !seen[v];
            if (used) seen[v] = true;
            buf[n++] = used ? v | 0x100u : 0;
        }
    } else {
        putIf(vs, mmSQ_VTX_SEMANTIC_0, 32);
    }
    // VS exports <-> PS inputs (both stages link through these). Only the entries in use: the VS's export
    // semantics up to its export count, the PS's inputs up to SPI_PS_IN_CONTROL_0's count (what the GPU and
    // the translator read). The registers past them keep whatever earlier shaders left, and hashing those
    // split every program into a variant per stale combination (BotW: ~6x the shaders)
    {
        const uint32_t exports = ((regs[mmSPI_VS_OUT_CONFIG] >> 1) & 0x1F) + 1;  // semantic ids, 4 per register
        for (uint32_t i = 0; i < 10; i++) {
            const uint32_t first = i * 4;
            const uint32_t keep = first >= exports ? 0 : exports - first >= 4 ? 0xFFFFFFFFu : (1u << (8 * (exports - first))) - 1;
            buf[n++] = regs[mmSPI_VS_OUT_ID_0 + i] & keep;
        }
    }
    put(mmSPI_VS_OUT_CONFIG, 1);
    put(mmPA_CL_VS_OUT_CNTL, 1);
    put(mmSPI_PS_IN_CONTROL_0, 2);
    {
        const uint32_t inputs = std::min<uint32_t>(regs[mmSPI_PS_IN_CONTROL_0] & 0x3F, 32);
        for (uint32_t i = 0; i < 32; i++) buf[n++] = i < inputs ? regs[mmSPI_PS_INPUT_CNTL_0 + i] : 0;
    }
    put(REGADDR::SQ_CONFIG, 1);
    putIf(!vs, mmCB_SHADER_MASK, 1);              // pixel exports
    putIf(!vs, mmCB_SHADER_CONTROL, 1);
    putIf(!vs, mmDB_SHADER_CONTROL, 1);
    putIf(!vs, mmSPI_INPUT_Z, 1);
    put(REGADDR::SX_ALPHA_TEST_CONTROL, 1);       // also read by a vertex path (viewport scale disabled)
    put(REGADDR::PA_CL_VTE_CNTL, 1);
    put(REGADDR::PA_CL_CLIP_CNTL, 1);
    // rasterization off (kill bit, or both faces culled): the decompiler leaves the position out
    buf[n++] = vs ? !((const LatteContextRegister*)regs)->IsRasterizationEnabled() : 0;
    putIf(!vs, REGADDR::CB_COLOR_CONTROL, 1);
    putIf(!vs, REGADDR::CB_TARGET_MASK, 1);
    putIf(!vs, mmCB_COLOR0_INFO, 8);
    uint32_t cbBase[8];
    for (int i = 0; i < 8; i++) {
        cbBase[i] = regs[mmCB_COLOR0_BASE + i] & ~0xFFu;
        buf[n++] = !vs && cbBase[i] != 0;
    }
    buf[n++] = vs ? 0 : regs[REGADDR::DB_DEPTH_CONTROL] & 0x83;
    // texture types and formats; sampling a bound render target switches to framebuffer fetch
    // (units outside the mask are zeros; only the mask's units are visited: most programs sample a few)
    memset(&buf[n], 0, (18 * 3 + 18 * 3) * 4);
    for (uint32_t m = unitMask & 0x3FFFF; m; m &= m - 1) {
        const int t = __builtin_ctz(m);
        const uint32_t* w = &regs[texBase + t * 7];
        buf[n + t * 3] = (w[0] & 7) | (w[4] & 0x300);
        buf[n + t * 3 + 1] = w[1] & 0x3F00000;
        uint32_t fb = 0, base = w[2] << 8;
        if (base)
            for (int i = 0; i < 8; i++)
                if (base == cbBase[i]) fb = 1 + i;
        buf[n + t * 3 + 2] = fb;
    }
    n += 18 * 3;
    // depth-compare samplers
    // (the unit's sampler in every stage's block: a superset of the one the decompiler reads)
    for (uint32_t m = unitMask & 0x3FFFF; m; m &= m - 1) {
        const int t = __builtin_ctz(m);
        for (int b = 0; b < 3; b++)
            buf[n + b * 18 + t] = regs[REGADDR::SQ_TEX_SAMPLER_WORD0_0 + (b * 18 + t) * 3] & 0xF8000000;
    }
    n += 18 * 3;
    if (g_key_diff) {
        int st = texBase == REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS ? 0 : 1;
        memcpy(g_key_gather[st], buf, n * 4);
        g_key_gather_n[st] = n;
    }
    if (L.n == n && L.in == h && !memcmp(L.buf[L.cur], buf, n * 4)) return L.out;
    L.cur ^= 1;
    L.in = h;
    L.n = n;
    return L.out = hash_bytes(buf, n * 4, h);
}
// debug (WWHD_KEY_DIFF): the words the latest stage_state_hash call gathered for this stage
static const uint32_t* last_key_words(bool vertex, uint32_t* n);
static const char* key_word_name(uint32_t i) {
    // the order of stage_state_hash's gather
    static const struct { uint32_t count; const char* name; } seg[] = {
        {32, "SQ_VTX_SEMANTIC"}, {10, "SPI_VS_OUT_ID"}, {1, "SPI_VS_OUT_CONFIG"}, {1, "PA_CL_VS_OUT_CNTL"},
        {2, "SPI_PS_IN_CONTROL"}, {32, "SPI_PS_INPUT_CNTL"}, {1, "SQ_CONFIG"}, {1, "CB_SHADER_MASK"},
        {1, "CB_SHADER_CONTROL"}, {1, "DB_SHADER_CONTROL"}, {1, "SPI_INPUT_Z"}, {1, "SX_ALPHA_TEST_CONTROL"},
        {1, "PA_CL_VTE_CNTL"}, {1, "PA_CL_CLIP_CNTL"}, {1, "CB_COLOR_CONTROL"}, {1, "CB_TARGET_MASK"},
        {8, "CB_COLOR_INFO"}, {8, "CB_BASE_SET"}, {1, "DB_DEPTH_CONTROL"}, {54, "TEXTURE_TYPE_FMT_FB"},
        {54, "SAMPLER_DEPTH_COMPARE"}};
    for (auto& g : seg) {
        if (i < g.count) return g.name;
        i -= g.count;
    }
    return "?";
}

static Shader* get_shader_uncached(const uint32_t* regs, bool vertex, LatteFetchShader* fs, uint64_t fsKey);
static void translate_shader(Shader* s, const uint32_t* regs, bool vertex, LatteFetchShader* fs, uint64_t base, uint32_t addr,
                             uint32_t size, bool async);
static std::mutex g_used_units_mu;  // also guards the translation time counters
static std::unordered_map<uint64_t, ProgramUse> g_program_uses;  // program -> its use (first translation)
static size_t g_translations = 0;  // shaders translated (render thread)
// the use of the program whose base key (program_hash ^ stage) this is, if a translation showed it
static ProgramUse program_use(uint64_t base) {
    ProgramHash* ph = g_program_hash_last;  // program_hash's entry for this program
    if (ph && ph->useKey == base) return ph->use;
    std::lock_guard<std::mutex> lk(g_used_units_mu);
    auto it = g_program_uses.find(base);
    if (it == g_program_uses.end()) return {};
    if (ph) { ph->useKey = base; ph->use = it->second; }
    return it->second;
}
static dispatch_queue_t translate_queue() {  // shader translation: draws wait on it
    static dispatch_queue_t q = dispatch_queue_create_with_target("wwhd.translate", DISPATCH_QUEUE_CONCURRENT,
                                                                   dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
    return q;
}
static dispatch_queue_t pipeline_queue() {  // pipeline builds: issued after translation, often hundreds at once
    static dispatch_queue_t q = dispatch_queue_create_with_target("wwhd.pipeline", DISPATCH_QUEUE_CONCURRENT,
                                                                   dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
    return q;
}

// shader lookups of each stage ([0] vertex, [1] pixel) since the start: the generation's fast path, full
// lookups, and full lookups that found the previous draw's shader again (a finer generation would have
// skipped those). Render thread; read by the [rt-ab] lines and the 300-frame [gfx] line.
static ShaderLookups g_shader_lookups{};
ShaderLookups shader_lookups() { return g_shader_lookups; }
void rt_trim_applied(bool on) { rprof::g_inline_ops = on; }

static Shader* get_shader(const uint32_t* regs, bool vertex, LatteFetchShader* fs, uint64_t fsKey) {
    // nothing shader-relevant changed since the previous draw: same shader. The draw sets the
    // primitive type without a register write (no generation bump); vertex keys read it (points, rects)
    // (lookaside_on: the stage's own generation; `split` keeps a generation from the other counter from matching)
    struct Last { uint64_t gen = 0, frame = ~0ull, fsKey = 0; uint32_t prim = 0; bool split = false; Shader* s = nullptr; };
    static Last last[2];
    Last& L = last[vertex ? 0 : 1];
    const int stage = vertex ? 0 : 1;
    const uint32_t prim = vertex ? regs[REGADDR::VGT_PRIMITIVE_TYPE] & 0x3F : 0;
    const bool split = g_lookaside;
    const uint64_t gen = split ? g_shader_gen_stage[stage] : g_shader_state_gen;
    if (L.gen == gen && L.split == split && L.frame == R.frame && (!vertex || (L.fsKey == fsKey && L.prim == prim))) {
        g_shader_lookups.fast[stage]++;
        // debug: WWHD_VERIFY_SHADER_GEN=1 recomputes the lookup anyway and logs a register filter that missed a change
        static const bool verify = getenv("WWHD_VERIFY_SHADER_GEN") != nullptr;
        if (verify) {
            Shader* fresh = get_shader_uncached(regs, vertex, fs, fsKey);
            static int logged = 0;
            if (fresh != L.s && logged++ < 50)
                LOG("[gfx] shader generation missed a change: %s %016llx -> %016llx", vertex ? "VS" : "PS",
                    (unsigned long long)(L.s ? L.s->key : 0), (unsigned long long)(fresh ? fresh->key : 0));
        }
        return L.s;
    }
    Shader* s = get_shader_uncached(regs, vertex, fs, fsKey);
    g_shader_lookups.full[stage]++;
    g_shader_lookups.same[stage] += s && s == L.s;
    L = Last{gen, R.frame, fsKey, prim, split, s};
    return s;
}

static void cache_record_shader(const uint32_t* regs, bool vertex);
static bool g_defer_compiles = false;
static std::vector<Shader*> g_deferred_shaders;

static void compile_deferred(Shader* s) {
    // every draw calls this: a plain load first (the compare-exchange takes the line exclusive: 3% of the render thread)
    if (s->state.load(std::memory_order_relaxed) != CS_DEFERRED) return;
    int expected = CS_DEFERRED;  // the background warm-up (warm_deferred_in_background) may take it first
    if (!s->state.compare_exchange_strong(expected, CS_PENDING)) return;
    if (!unpack_source(s)) {
        LOG("[gfx] shader %016llx: its packed MSL can't be unpacked", (unsigned long long)s->key);
        s->state = CS_FAILED;
        return;
    }
    compile_msl(s, s->dec->strBuf_shaderSource->c_str(), s->key);
}

// After the cache replay, every cached shader is compiled on a background thread instead of on its first
// draw (which waited or skipped the draw: a glitched frame wherever the game first used it, every session).
// Metal's own cache usually has the code, so this takes seconds, mostly while the title screen is up.
// WWHD_NO_BG_SHADER_WARM=1: compile on first use (and in the menus' spare frame time) as before.
static void warm_deferred_in_background(std::vector<Shader*> shaders) {
    if (getenv("WWHD_NO_BG_SHADER_WARM") || shaders.empty()) return;
    std::thread([list = std::move(shaders)] {
        const double t0 = now_ms();
        size_t n = 0;
        for (auto it = list.rbegin(); it != list.rend(); ++it) {  // newest recipes first: the latest sessions' areas
            while (g_compiles_in_flight >= 32) std::this_thread::sleep_for(std::chrono::microseconds(500));
            compile_deferred(*it);
            n++;
        }
        while (g_compiles_in_flight > 0 && now_ms() - t0 < 600000) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        LOG("[gfx] cached shaders compiled in the background: %zu in %.1f s", n, (now_ms() - t0) / 1000.0);
    }).detach();
}

// render thread: start the retry of a failed Metal compile when it is due (see kCompileAttempts).
// Shaders that failed to translate (no dec) never compiled and are not retried.
static void retry_failed_compile(Shader* s, bool now = false) {
    if (!s || !s->dec || s->state.load(std::memory_order_acquire) != CS_FAILED || !retry_due(s, now)) return;
    LOG("[gfx] retrying shader %016llx compile (attempt %d of %d)", (unsigned long long)s->key, s->attempts + 1, kCompileAttempts);
    s->state = CS_PENDING;
    compile_msl(s, s->dec->strBuf_shaderSource->c_str(), s->key);
}

// the wide key (stage_state_hash): the shader keys before the narrow ones, still the name a shader
// recipe's state resolves to in caches written before them. unitMask: the texture units the program
// samples (all 18 until its first translation is known)
static uint64_t wide_key(const uint32_t* regs, bool vertex, const LatteFetchShader* fs, uint64_t fsKey, uint64_t base,
                         uint32_t unitMask) {
    uint64_t key = stage_state_hash(regs, base ^ (unitMask == 0x3FFFF ? 0 : 0x5EED0001u),
                                    vertex ? REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS : REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS, unitMask,
                                    vertex ? fs : nullptr);
    if (vertex) key ^= fsKey * 31;
    if (vertex && regs[mmVGT_STRMOUT_EN]) {  // stream out: the decompiler emits buffer writes with these strides
        // only the four stride registers (+4 apart): the buffer bases and write offsets between them
        // change every frame and must not make new shaders
        uint32_t strides[4];
        for (int b = 0; b < 4; b++) strides[b] = regs[mmVGT_STRMOUT_VTX_STRIDE_0 + b * 4];
        key = hash_bytes(strides, sizeof strides, key ^ 0x5717E0u);
    }
    return key;
}

// WWHD_MTL_WIDE_SHADER_KEYS=1: one translation per wide key, as before the narrow keys (for comparisons)
static Shader* get_shader_wide(const uint32_t* regs, bool vertex, LatteFetchShader* fs, uint64_t fsKey, uint64_t base,
                               uint32_t addr, uint32_t size, uint32_t unitMask) {
    const uint64_t key = wide_key(regs, vertex, fs, fsKey, base, unitMask);
    auto it = g_shaders.find(key);
    if (it != g_shaders.end()) {
        // debug: WWHD_VERIFY_KEY=1 (with WWHD_KEEP_MSL=1) translates a lookup that hit an existing shader again and
        // compares the Metal source: a difference means the key dropped something the translation reads
        static const bool verifyKey = getenv("WWHD_VERIFY_KEY") != nullptr;
        if (verifyKey && it->second && it->second->dec && it->second->dec->strBuf_shaderSource) {
            Shader probe;
            const bool wasDefer = g_defer_compiles;
            g_defer_compiles = true;  // translate only
            translate_shader(&probe, regs, vertex, fs, base, addr, size, false);
            g_defer_compiles = wasDefer;
            if (!g_deferred_shaders.empty() && g_deferred_shaders.back() == &probe) g_deferred_shaders.pop_back();
            static std::atomic<uint64_t> checked{0}, differ{0};
            checked++;
            if (probe.dec && probe.dec->strBuf_shaderSource &&
                strcmp(probe.dec->strBuf_shaderSource->c_str(), it->second->dec->strBuf_shaderSource->c_str()) != 0) {
                if (differ++ < 20) {
                    char name[96];
                    snprintf(name, sizeof name, "build/keydiff_%016llx_%llu.metal", (unsigned long long)key, (unsigned long long)differ.load());
                    if (FILE* f = fopen(name, "w")) { fputs(probe.dec->strBuf_shaderSource->c_str(), f); fclose(f); }
                    snprintf(name, sizeof name, "build/keydiff_%016llx_kept.metal", (unsigned long long)key);
                    if (FILE* f = fopen(name, "w")) { fputs(it->second->dec->strBuf_shaderSource->c_str(), f); fclose(f); }
                    LOG("[verifykey] %s %08X key %016llx: same key, different translation", vertex ? "VS" : "PS", addr, (unsigned long long)key);
                }
            }
            if (checked % 20000 == 0) LOG("[verifykey] %llu duplicate lookups checked, %llu differed", (unsigned long long)checked.load(), (unsigned long long)differ.load());
        }
        return it->second;
    }
    if (g_key_diff && !g_cache_replaying) {
        // which part of the key made this program a new shader (compared with its first variant)
        struct First { std::vector<uint32_t> words; uint64_t fsKey; uint32_t mask; };
        static std::unordered_map<uint64_t, First> first;
        static std::map<std::string, uint64_t> tally;
        static uint64_t newKeys = 0;
        uint32_t n = 0;
        const uint32_t* w = last_key_words(vertex, &n);
        auto f = first.find(base);
        if (f == first.end()) {
            first.emplace(base, First{std::vector<uint32_t>(w, w + n), vertex ? fsKey : 0, unitMask});
        } else {
            std::set<std::string> diff;
            if (vertex && f->second.fsKey != fsKey) diff.insert("FETCH_SHADER");
            if (f->second.mask != unitMask) diff.insert("UNIT_MASK_LEARNED");
            for (uint32_t i = 0; i < n && i < f->second.words.size(); i++)
                if (w[i] != f->second.words[i]) diff.insert(key_word_name(i));
            if (diff.empty()) diff.insert(vertex && regs[mmVGT_STRMOUT_EN] ? "STREAMOUT_STRIDES?" : "OTHER");
            for (auto& d : diff) tally[std::string(vertex ? "VS " : "PS ") + d]++;
            if (++newKeys % 300 == 0) {
                std::vector<std::pair<uint64_t, std::string>> v;
                for (auto& [k, c] : tally) v.push_back({c, k});
                std::sort(v.rbegin(), v.rend());
                std::string line;
                for (size_t i = 0; i < v.size() && i < 10; i++) line += " " + v[i].second + "=" + std::to_string(v[i].first);
                LOG("[keydiff] %llu new variants of known programs; fields that differ:%s", (unsigned long long)newKeys, line.c_str());
            }
        }
    }

    auto* s = new Shader();
    s->noPosition = vertex && !((const LatteContextRegister*)regs)->IsRasterizationEnabled();
    s->key = key;
    g_shaders[key] = s;
    g_translations++;
    // new shaders during play are translated on worker threads, so a burst (entering a new area: hundreds
    // in one frame) runs on all cores instead of stalling the render thread; a draw whose shader is still
    // translating waits within the compile budget (wait_compiled), then is skipped for that frame.
    // Cache replay stays synchronous. WWHD_SYNC_TRANSLATE=1: translate in place (the old way).
    static const bool asyncTranslate = !getenv("WWHD_SYNC_TRANSLATE");
    // a program's first variant is translated here: its translation tells which texture units it samples,
    // and every later variant's key depends on that (stage_state_hash). Keyed before it is known, a burst
    // made duplicate variants. Later variants (the many) go to the workers.
    if (asyncTranslate && !g_cache_replaying && !g_defer_compiles && unitMask != 0x3FFFF) {
        cache_record_shader(regs, vertex);
        s->tstate = CS_PENDING;
        auto snap = std::make_shared<std::vector<uint32_t>>(regs, regs + 0x10000);  // the render thread moves on
        dispatch_async(translate_queue(), ^{
            translate_shader(s, snap->data(), vertex, fs, base, addr, size, true);
        });
        return s;
    }
    translate_shader(s, regs, vertex, fs, base, addr, size, false);
    return s;
}

// ---------------------------------------------------------------- narrow shader keys
// Two levels, as ZeldaWWHDRecomp's (ba509f2, after its Vulkan renderer; linkage words shared in
// gfx/shader_linkage.h), plus what this port's MSL translation and graphic packs read:
// - linkage: the program, the fetch shader (its key has the vertex strides, which choose between
//   vertex-descriptor and manual fetch) and gfx::gather_shader_linkage (with graphic-pack shaders, the
//   words their names hash: the whole VTE word, rect primitives); for vertex shaders also the whole PS
//   input table (VertexOut declares every PS input, written or not), whether rasterization is enabled
//   and rect emulation; for pixel shaders whether the depth buffer is active (the analyzer drops a
//   depth export without it).
// - variant: per texture unit the program samples, its dimension and integer format; for vertex
//   shaders, per exported parameter its semantic id and the PS input it lands in, and the stream-out
//   strides while stream out is on; for pixel shaders the data type of each colour buffer the shader
//   mask enables (graphic packs: all eight) and, per sampled unit, the colour buffers it could read
//   through framebuffer fetch (fetch_candidates). Units and exports come from the program's first
//   translation (ProgramUse).
// Render-target formats of targets the shader doesn't write or read, samplers (depth compare comes
// from the instruction) and the vertex shader's export table in pixel-shader keys are not in the key:
// the wide key had them, and every pairing and render target made a new translation. A shader is
// named by its narrow key in the recipe files (Shader::key); replaying a record also maps the wide key
// of its state to the shader, so caches and head starts written with wide keys keep resolving their
// pipelines. WWHD_MTL_SHADER_KEY_VERIFY=1 translates again once per new wide key that the narrow key
// gives an existing shader and compares the MSL and the binding metadata ("[gfx shader key]
// VIOLATION"); WWHD_MTL_WIDE_SHADER_KEYS=1 brings back the wide key. gx2's register class table
// (gx2/register_class.h) bumps the shader state generation for every register these words read.
static LatteDecompilerShader* translate_msl(const uint32_t* regs, bool vertex, LatteFetchShader* fs, uint64_t base, uint32_t addr,
                                            uint32_t size);
static uint64_t g_key_checks = 0, g_key_violations = 0;
static std::unordered_set<uint64_t> g_verified_wide;

static bool wide_shader_keys() {
    static const bool on = [] { const char* e = getenv("WWHD_MTL_WIDE_SHADER_KEYS"); return e && *e && strcmp(e, "0"); }();
    return on;
}
static bool key_verify() {
    static const bool on = [] { const char* e = getenv("WWHD_MTL_SHADER_KEY_VERIFY"); return e && *e && strcmp(e, "0"); }();
    return on;
}

static uint64_t linkage_key(const uint32_t* regs, bool vertex, const LatteFetchShader* fs, uint64_t seed) {
    std::array<uint32_t, kShaderLinkageWords + 1 + GPU7_PS_MAX_INPUTS + 1> words;
    size_t n = gather_shader_linkage(regs, vertex, fs, graphic_packs::has_shaders(), words.data());
    const auto& lcr = *(const LatteContextRegister*)regs;
    if (vertex) {
        n += gather_ps_input_table(regs, words.data() + n);
        words[n++] = (lcr.IsRasterizationEnabled() ? 1u : 0u) | (UseRectEmulation(lcr) ? 2u : 0u);
    } else {
        words[n++] = LatteMRT::GetActiveDepthBufferMask(lcr) ? 1u : 0u;
    }
    return hash_bytes(words.data(), n * 4, seed);
}

// The colour buffers active for a pixel shader writing `outputs` (LatteMRT::GetActiveColorBufferMask,
// which starts from the shader's written outputs).
static uint32_t active_color_buffers(const LatteContextRegister& lcr, const uint32_t* regs, uint32_t outputs) {
    if (lcr.CB_COLOR_CONTROL.get_SPECIAL_OP() == Latte::LATTE_CB_COLOR_CONTROL::E_SPECIALOP::DISABLE) return 0;
    const uint32_t channels = lcr.CB_TARGET_MASK.get_MASK();
    const uint32_t scissorW = lcr.PA_SC_GENERIC_SCISSOR_BR.get_BR_X(), scissorH = lcr.PA_SC_GENERIC_SCISSOR_BR.get_BR_Y();
    uint32_t mask = 0;
    for (uint32_t i = 0; i < 8; i++) {
        if (!(outputs & (1u << i)) || !((channels >> (i * 4)) & 0xF) || regs[mmCB_COLOR0_BASE + i] == 0) continue;
        const uint32_t size = regs[mmCB_COLOR0_SIZE + i];
        const uint32_t pitch = ((size & 0x3FF) + 1) << 3, height = ((((size >> 10) & 0xFFFFF) + 1) << 6) / pitch;
        if (pitch < scissorW || height < scissorH) continue;
        mask |= 1u << i;
    }
    return mask;
}
// The colour buffers a pixel shader's texture unit could read through framebuffer fetch: those the
// analyzer matches (LatteDecompilerAnalyzer.cpp, "check if textures are used as render targets": same
// address, format and tile mode, of a 2D single-mip texture) among the active colour buffers of every
// output the shader mask enables. The analyzer takes the first match among the outputs the program
// writes, which follow from the program and the shader mask (both in the key): this mask decides it.
static uint32_t fetch_candidates(const LatteContextRegister& lcr, const uint32_t* regs, uint32_t active, uint32_t unit) {
    const auto& tex = lcr.SQ_TEX_START_PS[unit];
    const uint32_t physAddr = tex.word2.get_BASE_ADDRESS() << 8;
    if (!physAddr || !active || tex.word0.get_DIM() != Latte::E_DIM::DIM_2D || tex.word5.get_LAST_LEVEL() != 0) return 0;
    const auto format = LatteTexture_ReconstructGX2Format(tex.word1, tex.word4);
    const uint32_t tileMode = (uint32_t)tex.word0.get_TILE_MODE();
    uint32_t m = 0;
    for (uint32_t i = 0; i < 8; i++)
        if ((active & (1u << i)) && (regs[mmCB_COLOR0_BASE + i] & 0xFFFFFF00) == physAddr &&
            LatteMRT::GetColorBufferFormat(i, lcr) == format && ((regs[mmCB_COLOR0_INFO + i] >> 8) & 0xF) == tileMode)
            m |= 1u << i;
    return m;
}

static uint64_t variant_key(const uint32_t* regs, bool vertex, const ProgramUse& use, uint64_t linkage) {
    std::array<uint32_t, LATTE_NUM_MAX_TEX_UNITS + 32 + 4 + 1> words;
    size_t n = 0;
    const auto& lcr = *(const LatteContextRegister*)regs;
    const uint32_t texBase = vertex ? REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS : REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS;
    uint32_t active = 0;
    if (!vertex) {
        // colour outputs the shader mask enables (graphic packs: every target's type is in their names)
        uint32_t enabled = 0;
        for (uint32_t i = 0; i < 8; i++)
            if ((regs[mmCB_SHADER_MASK] >> (4 * i)) & 0xF) enabled |= 1u << i;
        const uint32_t typed = graphic_packs::has_shaders() ? 0xFF : enabled;
        uint32_t types = 0;
        for (uint32_t i = 0; i < 8; i++)
            if (typed & (1u << i)) types |= (uint32_t)GetColorBufferDataType(i, lcr) << (2 * i);
        words[n++] = types;
        active = active_color_buffers(lcr, regs, enabled);
    }
    for (uint32_t m = use.units & 0x3FFFF; m; m &= m - 1) {
        const uint32_t unit = __builtin_ctz(m);
        const uint32_t* w = regs + texBase + unit * 7;
        // dimension (sampler type) and NUM_FORMAT_ALL == INT (integer sampler); analyzer.cpp
        uint32_t word = (w[0] & 7) | (((w[4] >> 8) & 3) == 1 ? 8u : 0u);
        if (!vertex) word |= fetch_candidates(lcr, regs, active, unit) << 8;
        words[n++] = word;
    }
    if (vertex) {
        // per exported parameter its semantic id and the PS input it lands in (location, flat,
        // noperspective), as _emitVSOutputs resolves it against the PS input table
        if (use.exports) {
            const uint32_t control0 = regs[mmSPI_PS_IN_CONTROL_0];
            const uint32_t inputs = std::min<uint32_t>(control0 & 0x3F, GPU7_PS_MAX_INPUTS);
            const uint32_t position = (control0 >> 8) & 1 ? (control0 >> 10) & 0x1F : 0xFFFFFFFFu;
            for (uint32_t i = 0; i < 32; ++i) {
                if (!(use.exports & (1u << i))) continue;
                const uint32_t semantic = (regs[mmSPI_VS_OUT_ID_0 + i / 4] >> (8 * (i % 4))) & 0xFF;
                uint32_t word = 0x7F000000u | semantic;  // no PS input (the export still names its semantic)
                for (uint32_t f = 0; f < inputs; ++f) {
                    if (f == position) continue;
                    const uint32_t control = regs[mmSPI_PS_INPUT_CNTL_0 + f];
                    if ((control & 0xFF) != semantic) continue;
                    word = 0x80000000u | semantic | (f << 8) | (control & (1u << 10) ? 1u << 16 : 0) | (control & (1u << 12) ? 1u << 17 : 0);
                    break;
                }
                words[n++] = word;
            }
        }
        if (regs[mmVGT_STRMOUT_EN])
            for (uint32_t buffer = 0; buffer < 4; ++buffer) words[n++] = regs[mmVGT_STRMOUT_VTX_STRIDE_0 + buffer * 4];
    }
    return hash_bytes(words.data(), n * 4, linkage ^ 0xC2B2AE3D27D4EB4Full);
}

// verify mode: the shared shader against a translation under the current registers
static void verify_key(const uint32_t* regs, bool vertex, LatteFetchShader* fs, uint32_t addr, uint32_t size, uint64_t base,
                       uint64_t wide, const Shader* shared) {
    if (shared->tstate.load(std::memory_order_acquire) == CS_PENDING || !shared->dec) return;  // still translating: next time
    if (!g_verified_wide.insert(wide).second) return;
    g_key_checks++;
    LatteDecompilerShader* ref = translate_msl(regs, vertex, fs, base, addr, size);
    const LatteDecompilerShader* a = shared->dec;
    const char* why = nullptr;
    if (!ref) why = "translation failed now";
    else if (strcmp(ref->strBuf_shaderSource->c_str(), a->strBuf_shaderSource->c_str())) why = "MSL differs";
    else if (memcmp(&ref->resourceMapping, &a->resourceMapping, sizeof a->resourceMapping)) why = "resource mapping differs";
    else if (memcmp(ref->textureRenderTargetIndex, a->textureRenderTargetIndex, sizeof a->textureRenderTargetIndex) ||
             memcmp(ref->textureUnitDim, a->textureUnitDim, sizeof a->textureUnitDim) ||
             memcmp(ref->textureIsIntegerFormat, a->textureIsIntegerFormat, sizeof a->textureIsIntegerFormat) ||
             memcmp(ref->textureUsesDepthCompare, a->textureUsesDepthCompare, sizeof a->textureUsesDepthCompare) ||
             memcmp(ref->textureUnitSamplerAssignment, a->textureUnitSamplerAssignment, sizeof a->textureUnitSamplerAssignment) ||
             ref->textureUnitListCount != a->textureUnitListCount ||
             memcmp(ref->textureUnitList, a->textureUnitList, sizeof a->textureUnitList))
        why = "texture metadata differs";
    else if (ref->pixelColorOutputMask != a->pixelColorOutputMask || ref->depthMask != a->depthMask ||
             ref->outputParameterMask != a->outputParameterMask)
        why = "output metadata differs";
    else {
        const auto &u = ref->uniform, &v = a->uniform;
        if (u.loc_remapped != v.loc_remapped || u.loc_uniformRegister != v.loc_uniformRegister ||
            u.count_uniformRegister != v.count_uniformRegister || u.loc_windowSpaceToClipSpaceTransform != v.loc_windowSpaceToClipSpaceTransform ||
            u.loc_alphaTestRef != v.loc_alphaTestRef || u.loc_pointSize != v.loc_pointSize || u.loc_fragCoordScale != v.loc_fragCoordScale ||
            memcmp(u.loc_framebufferFetchSize, v.loc_framebufferFetchSize, sizeof u.loc_framebufferFetchSize) ||
            u.uniformRangeSize != v.uniformRangeSize || u.list_ufTexRescale.size() != v.list_ufTexRescale.size() ||
            ref->list_remappedUniformEntries_register.size() != a->list_remappedUniformEntries_register.size() ||
            ref->list_remappedUniformEntries_bufferGroups.size() != a->list_remappedUniformEntries_bufferGroups.size())
            why = "uniform layout differs";
    }
    if (why) {
        g_key_violations++;
        LOG("[gfx shader key] VIOLATION %s %08X wide %016llx (shared %016llx): %s", vertex ? "vs" : "ps", addr,
            (unsigned long long)wide, (unsigned long long)shared->key, why);
    }
    if (ref) {
        delete ref->strBuf_shaderSource;
        delete ref;
    }
}

// Replays: the names the shader of these registers has in caches written with older keys. Its wide
// key (before the narrow shader keys; wideUnits: the program's units as known before its first
// translation), and for a vertex shader its narrow key over the fetch shader's wide key (before the
// fetch key was limited to the buffers the fetch shader reads). Pipeline recipes of those caches name
// their shaders by these.
static void map_old_names(const uint32_t* regs, bool vertex, const LatteFetchShader* fs, uint64_t fsKey, uint64_t base,
                          const ProgramUse& use, uint32_t wideUnits, Shader* s) {
    const uint64_t fsWide = vertex ? fetch_wide_key(regs) : fsKey;
    g_shaders.emplace(wide_key(regs, vertex, fs, fsWide, base, wideUnits), s);
    if (vertex && fsWide != fsKey) {
        const uint64_t linkage = linkage_key(regs, vertex, fs, base ^ fsWide * 31);
        g_shaders.emplace(use.known ? variant_key(regs, vertex, use, linkage) : linkage, s);
    }
}

static Shader* get_shader_uncached(const uint32_t* regs, bool vertex, LatteFetchShader* fs, uint64_t fsKey) {
    const uint32_t addr = regs[vertex ? mmSQ_PGM_START_VS : mmSQ_PGM_START_PS] << 8;
    const uint32_t size = regs[(vertex ? mmSQ_PGM_START_VS : mmSQ_PGM_START_PS) + 1] << 3;
    if (!addr || !size) return nullptr;
    const uint64_t base = program_hash(addr, size) ^ (vertex ? 0x1111 : 0x2222);
    ProgramUse use = program_use(base);
    if (wide_shader_keys()) return get_shader_wide(regs, vertex, fs, fsKey, base, addr, size, use.units);
    const uint64_t linkage = linkage_key(regs, vertex, fs, base ^ (vertex ? fsKey * 31 : 0));
    // a program's first translation shows its units and exports, which the variant words need; until
    // then (or when it failed) the linkage names its shader
    uint64_t key = use.known ? variant_key(regs, vertex, use, linkage) : linkage;
    auto it = g_shaders.find(key);
    if (it != g_shaders.end()) {
        Shader* shared = it->second;
        // replayed records name shaders by older keys: map them to the shader this state shares
        if (g_cache_replaying) map_old_names(regs, vertex, fs, fsKey, base, use, use.units, shared);
        if (key_verify() && (!g_cache_replaying || g_cache_report)) {
            // once per wide key, over the fetch shader's wide key: every state the narrow keys fold together
            // (`--shader-cache-report` checks every recorded state of the cache this way)
            const uint64_t wide = wide_key(regs, vertex, fs, vertex ? fetch_wide_key(regs) : fsKey, base, use.units);
            if (wide != shared->key) verify_key(regs, vertex, fs, addr, size, base, wide, shared);
        }
        return shared;
    }
    const uint32_t wideUnits = use.units;  // (all 18 before the program's first translation)

    auto* s = new Shader();
    s->noPosition = vertex && !((const LatteContextRegister*)regs)->IsRasterizationEnabled();
    s->key = key;
    g_translations++;
    // new shaders during play are translated on worker threads, so a burst (entering a new area: hundreds
    // in one frame) runs on all cores instead of stalling the render thread; a draw whose shader is still
    // translating waits within the compile budget (wait_compiled), then is skipped for that frame.
    // Cache replay stays synchronous. WWHD_SYNC_TRANSLATE=1: translate in place (the old way).
    static const bool asyncTranslate = !getenv("WWHD_SYNC_TRANSLATE");
    // a program's first translation is made here: it tells which texture units the program samples and
    // which parameters it exports, and every later variant's key depends on that. Later variants (the
    // many) go to the workers.
    if (asyncTranslate && !g_cache_replaying && !g_defer_compiles && use.known) {
        g_shaders[key] = s;
        cache_record_shader(regs, vertex);
        s->tstate = CS_PENDING;
        auto snap = std::make_shared<std::vector<uint32_t>>(regs, regs + 0x10000);  // the render thread moves on
        dispatch_async(translate_queue(), ^{
            translate_shader(s, snap->data(), vertex, fs, base, addr, size, true);
        });
        return s;
    }
    translate_shader(s, regs, vertex, fs, base, addr, size, false);
    if (!use.known && s->dec) {
        // learned now: the shader's name is its variant key (a failed translation stays under the linkage)
        use = program_use(base);
        if (use.known) s->key = key = variant_key(regs, vertex, use, linkage);
    }
    g_shaders[key] = s;  // (the recipe was recorded by translate_shader)
    if (g_cache_replaying) map_old_names(regs, vertex, fs, fsKey, base, use, wideUnits, s);
    return s;
}

// Graphic packs (mods/graphic_packs.h): Cemu names a Metal pixel shader replacement by the shader's base
// hash and its Metal aux hash (Cemu's LatteSHRC_CalcPSAuxHash): the Vulkan aux hash, then the units read
// through framebuffer fetch, each colour buffer's data type (Cemu's MTL_COLOR_FORMAT_TABLE) and whether a
// depth buffer is active.
static uint64_t pack_color_data_type(Latte::E_GX2SURFFMT f) {
    using F = Latte::E_GX2SURFFMT;
    enum : uint64_t { NONE, INT, UINT, FLOAT };  // Cemu's MetalDataType
    switch (f) {
    case F::INVALID_FORMAT: return NONE;
    case F::R8_UINT: case F::R8_G8_UINT: case F::R8_G8_B8_A8_UINT: case F::R10_G10_B10_A2_UINT: case F::A2_B10_G10_R10_UINT:
    case F::R16_UINT: case F::R16_G16_UINT: case F::R16_G16_B16_A16_UINT: case F::X24_G8_UINT: case F::X32_G8_UINT_X24:
    case F::R32_UINT: case F::R32_G32_UINT: case F::R32_G32_B32_A32_UINT:
        return UINT;
    case F::R8_SINT: case F::R8_G8_SINT: case F::R8_G8_B8_A8_SINT: case F::R10_G10_B10_A2_SINT: case F::R16_SINT:
    case F::R16_G16_SINT: case F::R16_G16_B16_A16_SINT: case F::R32_SINT: case F::R32_G32_SINT: case F::R32_G32_B32_A32_SINT:
        return INT;
    default: return FLOAT;  // the table's float formats and its fallback
    }
}
// withDepth false: without the depth buffer term (the Enhancements pack's reflection shaders are named so
// although their draws test depth: made with a Cemu whose hash left it out)
static uint64_t pack_ps_aux(const LatteDecompilerShader& d, const uint32_t* regs, bool withDepth = true) {
    uint64_t h = cemu_pack_hash::auxiliary(d, regs, false);
    for (uint32_t i = 0; i < d.textureUnitListCount; i++) h = std::rotl(h, 11) + d.textureRenderTargetIndex[d.textureUnitList[i]];
    const auto& lcr = *(const LatteContextRegister*)regs;
    for (uint32_t i = 0; i < 8; i++) h = std::rotl(h, 7) + pack_color_data_type(LatteMRT::GetColorBufferFormat(i, lcr));
    if (withDepth && LatteMRT::GetActiveDepthBufferMask(lcr)) h = std::rotl(h, 5) + 13;
    return h;
}
// Cemu's Metal vertex shader base hash: the Vulkan one plus the vertex strides when vertices are fetched
// in the shader (or rects), +51 when rasterizing, +349 when fetched in the shader (LatteSHRC_UpdateVSBaseHash)
static uint64_t pack_vs_base(uint64_t vulkanBase, const uint32_t* regs, const LatteFetchShader* fs) {
    const bool rect = (regs[Latte::REGADDR::VGT_PRIMITIVE_TYPE] & 0x3f) == 0x11;
    uint64_t h = vulkanBase;
    if (rect || fs->mtlFetchVertexManually)
        for (auto& g : fs->bufferGroups) {
            h += (regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + g.attributeBufferIndex * 7 + 2] >> 11) & 0xFFFF;
            h = std::rotl(h, 7);
        }
    if (!rect) {
        if (((const LatteContextRegister*)regs)->IsRasterizationEnabled()) h += 51;
        if (fs->mtlFetchVertexManually) h += 349;
    }
    return h;
}
// the blocks Cemu marks "predetermined by Cemu. Do not touch": a pack shader must declare the same ones
static std::string pack_interface(const std::string& src) {
    std::string out;
    for (const char* name : {"struct SupportBuffer {", "struct FragmentIn {", "struct FragmentOut {", "struct VertexIn {",
                             "struct VertexOut {"}) {
        size_t a = src.find(name);
        size_t b = a == std::string::npos ? a : src.find("};", a);
        if (b == std::string::npos) continue;
        for (size_t i = a; i < b; i++)
            if (!isspace((unsigned char)src[i])) out += src[i];
        out += '|';
    }
    return out;
}
// the replacement source a graphic pack has for this translation (empty: none), named base_aux
static std::string graphic_pack_source(const LatteDecompilerShader& d, const uint32_t* regs, bool vertex, LatteFetchShader* fs,
                                       uint32_t addr, uint32_t size, uint64_t& base, uint64_t& aux) {
    if (!graphic_packs::has_shaders() || (vertex && !fs)) return {};
    base = cemu_pack_hash::base(mem::ptr(addr), size, regs, vertex, fs);
    std::string src;
    if (vertex) {
        // the Metal hash; the Graphics pack's vertex shaders were named with an older Cemu: also the Vulkan one
        const uint64_t vulkanBase = base;
        aux = cemu_pack_hash::auxiliary(d, regs, true);
        src = graphic_packs::shader_source(base = pack_vs_base(vulkanBase, regs, fs), aux, true);
        if (getenv("WWHD_GPACK_LOG"))
            LOG("[gpack] vs %016llx_%016llx (vulkan %016llx)", (unsigned long long)base, (unsigned long long)aux,
                (unsigned long long)vulkanBase);
        if (src.empty()) src = graphic_packs::shader_source(base = vulkanBase, aux, true);
    } else {
        aux = pack_ps_aux(d, regs);
        if (getenv("WWHD_GPACK_LOG")) LOG("[gpack] ps %016llx_%016llx", (unsigned long long)base, (unsigned long long)aux);
        src = graphic_packs::shader_source(base, aux, false);
        if (src.empty()) src = graphic_packs::shader_source(base, aux = pack_ps_aux(d, regs, false), false);
    }
    return src;
}
static void apply_graphic_pack(LatteDecompilerShader* dec, const uint32_t* regs, bool vertex, LatteFetchShader* fs, uint32_t addr,
                               uint32_t size) {
    if (!dec || !dec->strBuf_shaderSource) return;
    const char* stage = vertex ? "vs" : "ps";
    uint64_t base = 0, aux = 0;
    const std::string src = graphic_pack_source(*dec, regs, vertex, fs, addr, size, base, aux);
    if (src.empty()) return;
    const std::string ours = dec->strBuf_shaderSource->c_str();
    if (pack_interface(src) != pack_interface(ours)) {
        LOG("[gpack] %s %016llx_%016llx: interface differs from this port's translation, not replaced\n  pack: %s\n  ours: %s",
            stage, (unsigned long long)base, (unsigned long long)aux, pack_interface(src).c_str(), pack_interface(ours).c_str());
        return;
    }
    dec->strBuf_shaderSource->reset();
    dec->strBuf_shaderSource->add(std::string_view(src));
    LOG("[gpack] %s %016llx_%016llx replaced (shader %08X)", stage, (unsigned long long)base, (unsigned long long)aux, addr);
}

// translation and compile start of a new shader: on the render thread, or on a worker (async: regs is a
// snapshot, and s->tstate is published when s->dec is set or translation failed)
static void translate_shader(Shader* s, const uint32_t* regs, bool vertex, LatteFetchShader* fs, uint64_t base, uint32_t addr,
                             uint32_t size, bool async) {
    struct Publish {
        Shader* s;
        bool async;
        ~Publish() { if (async) compile_done(s->tstate, s->state.load() == CS_FAILED && !s->dec ? CS_FAILED : CS_READY); }
    } publish{s, async};
    double t0 = now_ms();
    s->dec = translate_msl(regs, vertex, fs, base, addr, size);
    if (!s->dec) {
        LOG("[gfx] %s shader %08X failed to translate", vertex ? "vertex" : "pixel", addr);
        s->state = CS_FAILED;
        return;
    }
    {
        ProgramUse use;
        use.units = 0;
        for (int u = 0; u < s->dec->textureUnitListCount; u++) use.units |= 1u << s->dec->textureUnitList[u];
        use.exports = vertex ? s->dec->outputParameterMask : 0;
        use.known = true;
        std::lock_guard<std::mutex> lk(g_used_units_mu);
        g_program_uses.emplace(base, use);  // the first translation's (later ones don't replace it)
    }
    if (!async) cache_record_shader(regs, vertex);
    double t1 = now_ms();
    {
        std::lock_guard<std::mutex> lk(g_used_units_mu);
        g_t_decompile += t1 - t0;
    }
    // debug: WWHD_MSL_PATCH=file.metal with WWHD_MSL_PATCH_MATCH=text replaces the source of every pixel
    // shader whose translation contains that text (to bisect a shader by editing its output)
    if (!vertex && s->dec && s->dec->strBuf_shaderSource) {
        static const char* patchFile = getenv("WWHD_MSL_PATCH");
        static const char* patchMatch = getenv("WWHD_MSL_PATCH_MATCH");
        if (patchFile && patchMatch && strstr(s->dec->strBuf_shaderSource->c_str(), patchMatch)) {
            if (FILE* f = fopen(patchFile, "rb")) {
                std::string src;
                char buf[65536];
                size_t n;
                while ((n = fread(buf, 1, sizeof buf, f)) > 0) src.append(buf, n);
                fclose(f);
                s->dec->strBuf_shaderSource->reset();
                s->dec->strBuf_shaderSource->add(std::string_view(src));  // the growing overload
                LOG("[gfx] shader %016llx: source replaced from %s", (unsigned long long)s->key, patchFile);
            }
        }
    }
    if (getenv("WWHD_DUMP_SHADERS")) {
        mkdir("shaders", 0755);
        char name[96];
        snprintf(name, sizeof name, "shaders/%s_%08X_%016llx.metal", vertex ? "vs" : "ps", addr, (unsigned long long)s->key);
        if (FILE* f = fopen(name, "w")) { fputs(s->dec->strBuf_shaderSource->c_str(), f); fclose(f); }
    }
    if (g_defer_compiles) {
        s->state = CS_DEFERRED;  // cache replay: compile on first use or gradually in the background
        g_deferred_shaders.push_back(s);
        pack_source(s);
    } else {
        compile_msl(s, s->dec->strBuf_shaderSource->c_str(), s->key);
    }
    {
        std::lock_guard<std::mutex> lk(g_used_units_mu);
        g_t_msl += now_ms() - t1;
    }
    static std::atomic<uint32_t> count{0};
    if (++count % 100 == 0) LOG("[gfx] %u shaders translated", count.load());
}

// GX2 program -> MSL, graphic pack replacement applied; nullptr if the translation failed. Any thread.
static LatteDecompilerShader* translate_msl(const uint32_t* regs, bool vertex, LatteFetchShader* fs, uint64_t base, uint32_t addr,
                                            uint32_t size) {
    LatteShader_UpdatePSInputs((uint32*)regs);
    LatteDecompilerOptions opt;
    // the GPU's MUL/MULADD give 0*anything=0 (rsqrt(0)*0 is NaN otherwise: black letter in the Rito
    // mail sorting game); Cemu's default too. WWHD_STRICT_MUL=0 turns it off for comparisons
    static const bool strictMul = !getenv("WWHD_STRICT_MUL") || strcmp(getenv("WWHD_STRICT_MUL"), "0");
    opt.strictMul = strictMul;
    opt.useTFViaSSBO = true;  // stream out (BotW): the vertex shader writes guest memory through sb (see StreamoutDraw)
    if (!vertex && graphic_packs::has_shaders())
        opt.legacyGraphicPackUniforms = graphic_packs::has_base(cemu_pack_hash::base(mem::ptr(addr), size, regs, false, nullptr), false);
    opt.emulateSamplerLodBias = true;  // Metal samplers have no LOD bias: the shader adds it (gfx/sampler_lod_bias.h)
    LatteDecompilerOutput_t out{};
    auto translate = [&] {
        out = LatteDecompilerOutput_t{};
        if (vertex)
            LatteDecompiler_DecompileVertexShader(base, (uint32*)regs, mem::ptr(addr), size, fs, opt, &out);
        else
            LatteDecompiler_DecompilePixelShader(base, (uint32*)regs, mem::ptr(addr), size, opt, &out);
        return out.shader && !out.shader->hasError && out.shader->strBuf_shaderSource;
    };
    bool ok = translate();
    if (ok && graphic_packs::has_shaders() &&
        std::any_of(std::begin(out.uniformOffsetsVK.offset_texLodBias), std::end(out.uniformOffsetsVK.offset_texLodBias),
                    [](sint32 o) { return o >= 0; })) {
        uint64_t packBase, packAux;
        if (!graphic_pack_source(*out.shader, regs, vertex, fs, addr, size, packBase, packAux).empty()) {
            // a graphic pack replaces this shader: translate it as Cemu does, so its interface matches
            delete out.shader->strBuf_shaderSource;
            delete out.shader;
            opt.emulateSamplerLodBias = false;
            ok = translate();
        }
    }
    if (!ok) return nullptr;
    LatteDecompilerShader* dec = FinishDecompiledShader(out);
    apply_graphic_pack(dec, regs, vertex, fs, addr, size);
    return dec;
}

// ---------------------------------------------------------------- conversions
static MTLBlendFactor blend_factor(uint32_t f) {
    switch (f) {
    case 0x00: return MTLBlendFactorZero;
    case 0x01: return MTLBlendFactorOne;
    case 0x02: return MTLBlendFactorSourceColor;
    case 0x03: return MTLBlendFactorOneMinusSourceColor;
    case 0x04: case 0x0B: return MTLBlendFactorSourceAlpha;
    case 0x05: case 0x0C: return MTLBlendFactorOneMinusSourceAlpha;
    case 0x06: return MTLBlendFactorDestinationAlpha;
    case 0x07: return MTLBlendFactorOneMinusDestinationAlpha;
    case 0x08: return MTLBlendFactorDestinationColor;
    case 0x09: return MTLBlendFactorOneMinusDestinationColor;
    case 0x0A: return MTLBlendFactorSourceAlphaSaturated;
    case 0x0D: return MTLBlendFactorBlendColor;
    case 0x0E: return MTLBlendFactorOneMinusBlendColor;
    case 0x0F: return MTLBlendFactorSource1Color;
    case 0x10: return MTLBlendFactorOneMinusSource1Color;
    case 0x11: return MTLBlendFactorSource1Alpha;
    case 0x12: return MTLBlendFactorOneMinusSource1Alpha;
    case 0x13: return MTLBlendFactorBlendAlpha;
    case 0x14: return MTLBlendFactorOneMinusBlendAlpha;
    default: return MTLBlendFactorOne;
    }
}
static MTLBlendOperation blend_op(uint32_t f) {
    switch (f) {
    case 1: return MTLBlendOperationSubtract;
    case 2: return MTLBlendOperationMin;
    case 3: return MTLBlendOperationMax;
    case 4: return MTLBlendOperationReverseSubtract;
    default: return MTLBlendOperationAdd;
    }
}
static MTLCompareFunction compare_func(uint32_t f) {
    static const MTLCompareFunction t[8] = {MTLCompareFunctionNever, MTLCompareFunctionLess, MTLCompareFunctionEqual,
                                            MTLCompareFunctionLessEqual, MTLCompareFunctionGreater, MTLCompareFunctionNotEqual,
                                            MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways};
    return t[f & 7];
}
static MTLStencilOperation stencil_op(uint32_t f) {
    static const MTLStencilOperation t[8] = {MTLStencilOperationKeep, MTLStencilOperationZero, MTLStencilOperationReplace,
                                             MTLStencilOperationIncrementClamp, MTLStencilOperationDecrementClamp,
                                             MTLStencilOperationInvert, MTLStencilOperationIncrementWrap,
                                             MTLStencilOperationDecrementWrap};
    return t[f & 7];
}

// ---------------------------------------------------------------- pipelines
struct Pipeline {
    id<MTLRenderPipelineState> state = nil;   // valid once status == CS_READY
    std::atomic<int> status{CS_PENDING};
    int attempts = 0;                         // builds started (render thread)
    uint64_t retryFrame = 0;                  // a failed build is retried from this frame on (0: not scheduled)
    bool bound = false;                       // a draw asked for it (not only the background build)
};
static std::unordered_map<uint64_t, Pipeline*> g_pipelines;
static size_t g_pipelines_bound = 0;  // pipelines draws asked for this session, of all those built
// for the hitch log (metal_main.mm): shader and pipeline work so far
void compile_counters(size_t* shaders, size_t* pipelines, double* decompileMs, double* mslMs) {
    *shaders = g_translations;
    *pipelines = g_pipelines.size();
    *decompileMs = g_t_decompile;
    *mslMs = g_t_msl;
}

// Wind Waker ambient-occlusion fixes: no BotW pass to apply them to (the renderer API keeps the entries)
int ao_mode() { return 0; }
void set_ao_mode(int) {}

// Draws whose shaders or pipeline are still compiling used to be skipped, which makes objects blink
// for a few frames after entering a new area. Instead wait for the compile, up to a per-frame budget
// (WWHD_COMPILE_WAIT_MS, default 25; the game's frame is 33 ms and the GPU needs ~4 ms of it).
// Pipelines built ahead of use (cache replay, head start) never wait.
// Skipping is only harmless for targets the game redraws every frame. A draw into a target that is
// new or wasn't drawn in the previous frame may be the only one its result gets (a buffer rendered
// once, at a load or after a photo, or a pass's first frame), and a skipped one would leave that
// result missing for as long as the game keeps using it (issue #47: the light buffer sampled before
// its first render, black shadows for the session; the Picto Box colour-grading volume). Those draws
// wait for their compile without the budget, like the Vulkan renderer does for every draw.
static bool g_building_ahead = false;
static bool g_log_uniforms = false;  // [arraydraw]: this draw's uniforms are logged too
// F12 capture: programs whose uniforms are dumped (WWHD_UB_DUMP=<program address>[,...])
static bool ub_dump_program(uint32_t prog) {
    static const std::vector<uint32_t> progs = [] {
        std::vector<uint32_t> v;
        for (const char* p = getenv("WWHD_UB_DUMP"); p && *p; p += *p == ',') {
            char* e;
            v.push_back((uint32_t)strtoul(p, &e, 16));
            if (e == p) break;
            p = e;
        }
        return v;
    }();
    return std::find(progs.begin(), progs.end(), prog) != progs.end();
}
static bool g_draw_must_run = false;  // the current draw writes a target that isn't redrawn every frame
// render target address -> its draw history. Every draw in a target's first frame waits (upstream
// 26c9114: a later draw of that frame may be the only one of its result).
struct TargetDrawHistory {
    bool valid = false, firstFrame = false;
    uint64_t lastFrame = 0;
    bool must_wait(uint64_t frame) const {
        if (!valid) return true;
        if (frame == lastFrame) return firstFrame;
        return frame < lastFrame || frame - lastFrame != 1;
    }
    void drawn(uint64_t frame) {
        firstFrame = must_wait(frame);
        lastFrame = frame;
        valid = true;
    }
};
static std::unordered_map<uint32_t, TargetDrawHistory> g_target_drawn;
// BotW: only the screen-shaped targets (the view and its reductions) are redrawn whole every frame.
// Data targets (grass and terrain maps updated a few tiles a frame, shadow maps, lookup tables) keep
// what a draw wrote for as long as the game uses it: a skipped tile stays wrong (flat grass). Their
// draws always wait. WWHD_SKIP_DATA_DRAWS=1: the old rule (skippable when drawn the frame before).
static bool target_must_run(uint32_t addr, uint32_t w, uint32_t h) {
    static const bool old = getenv("WWHD_SKIP_DATA_DRAWS") != nullptr;
    const float r = h ? (float)w * 9.0f / ((float)h * 16.0f) : 0.0f;
    const bool screen = w >= 160 && r > 0.97f && r < 1.03f;
    if (!screen && !old) return true;
    auto it = g_target_drawn.find(addr);
    return it == g_target_drawn.end() || it->second.must_wait(R.frame);
}
static bool color_must_run(const uint32_t* regs, int i) {
    return target_must_run(regs[mmCB_COLOR0_BASE + i], regs[mmCB_COLOR0_TILE + i] & 0xFFFF, regs[mmCB_COLOR0_FRAG + i]);
}
static bool depth_must_run(const uint32_t* regs) {
    const uint32_t wh = regs[mmDB_HTILE_DATA_BASE];  // our convention: width << 16 | height
    return target_must_run(regs[mmDB_DEPTH_BASE], wh >> 16, wh & 0xFFFF);
}
static uint64_t g_must_run_waits = 0;
static double g_must_run_wait_ms = 0;
std::atomic<double> g_compile_wait_ms{0};  // render thread time spent waiting for compiles (hitch log)
static bool wait_compiled(const std::atomic<int>& st) {
    // 12 ms: a draw skipped while its compile runs shows as a glitched frame; waiting made dips when new
    // areas brought hundreds of shaders a frame, which (with the variant key fixed) they no longer do
    static const double budgetMs = getenv("WWHD_COMPILE_WAIT_MS") ? atof(getenv("WWHD_COMPILE_WAIT_MS")) : 12.0;
    if (g_building_ahead) return st.load(std::memory_order_acquire) == CS_READY;
    static uint64_t frame = ~0ull;
    static double spent = 0;
    if (frame != R.frame) { frame = R.frame; spent = 0; }
    if (st.load(std::memory_order_acquire) != CS_PENDING) return st.load(std::memory_order_acquire) == CS_READY;
    if (g_draw_must_run) {
        double t0 = now_ms();
        {
            std::unique_lock<std::mutex> lk(g_compile_mu);
            g_compile_cv.wait(lk, [&] { return st.load(std::memory_order_acquire) != CS_PENDING; });
        }
        double dt = now_ms() - t0;
        spent += dt;
        g_compile_wait_ms = g_compile_wait_ms.load() + dt;
        g_must_run_waits++;
        g_must_run_wait_ms += dt;
        static int logged = 0;
        if (dt >= 30 && logged++ < 50)
            LOG("[gfx] frame %llu: waited %.0f ms for a compile (draw into a target not redrawn every frame)", (unsigned long long)R.frame, dt);
        return st.load(std::memory_order_acquire) == CS_READY;
    }
    if (spent >= budgetMs) return false;
    double t0 = now_ms();
    {
        std::unique_lock<std::mutex> lk(g_compile_mu);
        g_compile_cv.wait_for(lk, std::chrono::duration<double, std::milli>(budgetMs - spent),
                              [&] { return st.load(std::memory_order_acquire) != CS_PENDING; });
    }
    spent += now_ms() - t0;
    g_compile_wait_ms = g_compile_wait_ms.load() + (now_ms() - t0);
    return st.load(std::memory_order_acquire) == CS_READY;
}

// Render target formats a pipeline is built for (GX2 surface formats; 0 = no attachment)
struct TargetFormats {
    uint32_t color[8] = {};
    uint32_t depth = 0;
};
static void cache_record_pipeline(const uint32_t* regs, Shader* vs, Shader* ps, const LatteFetchShader* fs, uint64_t fsKey,
                                  const TargetFormats& t);
// write-mask nibbles cleared for the draw being set up: colour slots of a merged render pass that
// the draw does not target (see ensure_pass); part of the pipeline key and of its cache recipe
static uint32_t g_target_mask_clear = 0;

// A pipeline's name: its shaders, the fetch shader (whose key holds the strides of the buffers it
// reads: the vertex descriptor's), the attachments' Metal formats, blending and the write mask.
static uint64_t pipeline_key(const uint32_t* regs, Shader* vs, Shader* ps, uint64_t fsKey, const TargetFormats& tf,
                             const FormatInfo* cfmt, const FormatInfo& dfmt, uint32_t targetMask) {
    uint64_t h = hash_bytes(&vs, sizeof(vs));
    h = hash_bytes(&ps, sizeof(ps), h);
    h ^= fsKey;
    for (int i = 0; i < 8; i++) {
        uint32_t f = tf.color[i] ? (uint32_t)cfmt[i].pixel : 0;
        h = hash_bytes(&f, 4, h);
    }
    uint32_t df = tf.depth ? (uint32_t)dfmt.pixel : 0;
    h = hash_bytes(&df, 4, h);
    h = hash_regs(regs, REGADDR::CB_BLEND0_CONTROL, 8, h);
    h = hash_regs(regs, REGADDR::CB_COLOR_CONTROL, 1, h);
    h = hash_bytes(&targetMask, 4, h);
    // vertices only (stream-out passes, both faces culled): follows the vertex shader, which the
    // decompiler built without a position output under the same rule (a raster pipeline would fail to
    // build; cache replays have no rasterizer registers here, the shader's own registers decided)
    h ^= vs->noPosition ? 0x9E3779B97F4A7C15ull : 0;
    return h;
}

static id<MTLRenderPipelineState> get_pipeline(const uint32_t* regs, Shader* vs, Shader* ps, LatteFetchShader* fs,
                                               uint64_t fsKey, const TargetFormats& tf) {
    // lookaside: the previous draw's pipeline when everything pipeline_key reads is the same (consecutive
    // draws mostly share it); only a ready one, the rest (pending, failed, retries) takes the full path
    struct Memo {
        Shader *vs = nullptr, *ps = nullptr;
        uint64_t fsKey = 0;
        TargetFormats tf;
        uint32_t blend[8] = {}, colorControl = 0, targetMask = 0;
        bool noPosition = false;
        Pipeline* pl = nullptr;
    };
    static Memo memo;
    const uint32_t targetMaskIn = regs[REGADDR::CB_TARGET_MASK] & ~g_target_mask_clear;
    const bool useMemo = g_lookaside && !g_building_ahead;
    if (useMemo && memo.pl && memo.vs == vs && memo.ps == ps && memo.fsKey == fsKey && memo.noPosition == vs->noPosition &&
        memo.targetMask == targetMaskIn && memo.colorControl == regs[REGADDR::CB_COLOR_CONTROL] &&
        !memcmp(&memo.tf, &tf, sizeof tf) && !memcmp(memo.blend, regs + REGADDR::CB_BLEND0_CONTROL, sizeof memo.blend) &&
        memo.pl->status.load(std::memory_order_acquire) == CS_READY) {
        g_lookaside_counts.pipelineHits++;
        return memo.pl->state;
    }
    FormatInfo cfmt[8], dfmt;
    for (int i = 0; i < 8; i++)
        if (tf.color[i]) cfmt[i] = format_info(tf.color[i], false);
    if (tf.depth) dfmt = format_info(tf.depth, true);
    const uint32_t targetMask = regs[REGADDR::CB_TARGET_MASK] & ~g_target_mask_clear;
    const uint64_t h = pipeline_key(regs, vs, ps, fsKey, tf, cfmt, dfmt, targetMask);
    const bool rasterKill = vs->noPosition;
    auto it = g_pipelines.find(h);
    Pipeline* pl;
    if (it != g_pipelines.end()) {
        pl = it->second;
        if (!pl->bound && !g_building_ahead) { pl->bound = true; g_pipelines_bound++; }
        if (useMemo) {  // (bound: a memo hit never needs to mark it)
            memo.vs = vs, memo.ps = ps, memo.fsKey = fsKey, memo.tf = tf, memo.noPosition = vs->noPosition;
            memcpy(memo.blend, regs + REGADDR::CB_BLEND0_CONTROL, sizeof memo.blend);
            memo.colorControl = regs[REGADDR::CB_COLOR_CONTROL], memo.targetMask = targetMaskIn, memo.pl = pl;
        }
        // a failed build is retried a few times on later frames (see kCompileAttempts)
        if (pl->status.load(std::memory_order_acquire) != CS_FAILED || !retry_due(pl, g_draw_must_run))
            return wait_compiled(pl->status) ? pl->state : nil;
        LOG("[gfx] retrying pipeline %016llx (attempt %d of %d)", (unsigned long long)h, pl->attempts + 1, kCompileAttempts);
        pl->status = CS_PENDING;
    } else {
        pl = new Pipeline();
        g_pipelines[h] = pl;
        if (!g_building_ahead) { pl->bound = true; g_pipelines_bound++; }
        cache_record_pipeline(regs, vs, ps, fs, fsKey, tf);
    }
    const int attempt = ++pl->attempts;
    const bool injectFailure = attempt <= g_test_fail_compiles;
    auto pipelineFailed = [h, attempt](NSError* err) {
        const char* why = err ? err.localizedDescription.UTF8String : "no error given";
        LOG("[gfx] pipeline %016llx creation failed (attempt %d of %d%s): %s", (unsigned long long)h, attempt, kCompileAttempts,
            attempt < kCompileAttempts ? ", will retry" : "", why ? why : "?");
    };

    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = vs->fn;
    d.fragmentFunction = rasterKill ? nil : ps->fn;
    d.rasterizationEnabled = !rasterKill;
    if (!fs->mtlFetchVertexManually) {
        MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
        for (auto& g : fs->bufferGroups) {
            uint32_t minStride = 0;
            bool instanced = false;
            for (sint32 j = 0; j < g.attribCount; j++) {
                auto& a = g.attrib[j];
                sint32 loc = vs->dec->resourceMapping.attributeMapping[a.semanticId];
                if (loc < 0) continue;
                vd.attributes[loc].offset = a.offset;
                vd.attributes[loc].bufferIndex = GET_MTL_VERTEX_BUFFER_INDEX(a.attributeBufferIndex);
                vd.attributes[loc].format = (MTLVertexFormat)GetMtlVertexFormat(a.format);
                minStride = std::max(minStride, a.offset + GetMtlVertexFormatSize(a.format));
                if (a.fetchType == LatteConst::VertexFetchType2::INSTANCE_DATA) instanced = true;
            }
            uint32_t stride = vertex_stride(regs, g.attributeBufferIndex);
            auto layout = vd.layouts[GET_MTL_VERTEX_BUFFER_INDEX(g.attributeBufferIndex)];
            if (stride == 0) {
                stride = minStride;
                layout.stepFunction = MTLVertexStepFunctionConstant;
                layout.stepRate = 0;
            } else {
                layout.stepFunction = instanced ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
            }
            layout.stride = (stride + 3) & ~3u;
        }
        d.vertexDescriptor = vd;
    }
    uint32_t blendMask = (regs[REGADDR::CB_COLOR_CONTROL] >> 8) & 0xFF;
    for (int i = 0; i < 8; i++) {
        if (!tf.color[i]) continue;
        auto ca = d.colorAttachments[i];
        ca.pixelFormat = cfmt[i].pixel;
        uint32_t m = (targetMask >> (4 * i)) & 0xF;
        ca.writeMask = ((m & 1) ? MTLColorWriteMaskRed : 0) | ((m & 2) ? MTLColorWriteMaskGreen : 0) |
                       ((m & 4) ? MTLColorWriteMaskBlue : 0) | ((m & 8) ? MTLColorWriteMaskAlpha : 0);
        if ((blendMask & (1 << i)) && cfmt[i].kind == FormatInfo::FLOAT) {
            LATTE_CB_BLENDN_CONTROL b;
            uint32_t raw = regs[REGADDR::CB_BLEND0_CONTROL + i];
            memcpy(&b, &raw, 4);
            ca.blendingEnabled = YES;
            ca.rgbBlendOperation = blend_op((uint32_t)b.get_COLOR_COMB_FCN());
            ca.sourceRGBBlendFactor = blend_factor((uint32_t)b.get_COLOR_SRCBLEND());
            ca.destinationRGBBlendFactor = blend_factor((uint32_t)b.get_COLOR_DSTBLEND());
            if (b.get_SEPARATE_ALPHA_BLEND()) {
                ca.alphaBlendOperation = blend_op((uint32_t)b.get_ALPHA_COMB_FCN());
                ca.sourceAlphaBlendFactor = blend_factor((uint32_t)b.get_ALPHA_SRCBLEND());
                ca.destinationAlphaBlendFactor = blend_factor((uint32_t)b.get_ALPHA_DSTBLEND());
            } else {
                ca.alphaBlendOperation = ca.rgbBlendOperation;
                ca.sourceAlphaBlendFactor = ca.sourceRGBBlendFactor;
                ca.destinationAlphaBlendFactor = ca.destinationRGBBlendFactor;
            }
        }
    }
    if (tf.depth) {
        d.depthAttachmentPixelFormat = dfmt.pixel;
        if (dfmt.stencil) d.stencilAttachmentPixelFormat = dfmt.pixel;
    }
    if (g_sync_shaders) {
        NSError* err = nil;
        double t0 = now_ms();
        pl->state = injectFailure ? nil : [R.device newRenderPipelineStateWithDescriptor:d error:&err];
        g_t_pipeline += now_ms() - t0;
        if (!pl->state) pipelineFailed(err);
        pl->status = pl->state ? CS_READY : CS_FAILED;
        return pl->state;
    }
    g_compiles_in_flight++;
    // even the asynchronous call does real work on the caller (descriptor checks, the GPU-code cache
    // lookup): ~0.1 ms each, so a burst of hundreds stalled the render thread. Issued from a worker.
    // WWHD_SYNC_TRANSLATE=1 issues them here.
    static const bool fromWorker = !getenv("WWHD_SYNC_TRANSLATE");
    void (^issue)(void) = ^{
        [R.device newRenderPipelineStateWithDescriptor:d completionHandler:^(id<MTLRenderPipelineState> p, NSError* err) {
            g_compiles_in_flight--;
            if (injectFailure) p = nil;
            if (!p) pipelineFailed(err);
            pl->state = p;
            compile_done(pl->status, p ? CS_READY : CS_FAILED);
        }];
    };
    if (fromWorker) dispatch_async(pipeline_queue(), issue);
    else issue();
    return wait_compiled(pl->status) ? pl->state : nil;
}

static std::unordered_map<uint64_t, id<MTLDepthStencilState>> g_depth_states;

static id<MTLDepthStencilState> get_depth_state(const uint32_t* regs, bool hasDepth) {
    LATTE_DB_DEPTH_CONTROL dc;
    uint32_t raw = regs[REGADDR::DB_DEPTH_CONTROL];
    memcpy(&dc, &raw, 4);
    uint32_t key[3] = {raw, regs[REGADDR::DB_STENCILREFMASK] & 0xFFFF00, regs[REGADDR::DB_STENCILREFMASK_BF] & 0xFFFF00};
    // lookaside: the previous draw's state when its key words are the same
    static uint32_t lastKey[3];
    static bool lastDepth = false;
    static __unsafe_unretained id<MTLDepthStencilState> last = nil;  // (g_depth_states holds it)
    if (g_lookaside && last && lastDepth == hasDepth && !memcmp(lastKey, key, sizeof key)) {
        g_lookaside_counts.depthHits++;
        return last;
    }
    uint64_t h = hash_bytes(key, 12) ^ hasDepth;
    auto it = g_depth_states.find(h);
    if (it != g_depth_states.end()) {
        memcpy(lastKey, key, sizeof key), lastDepth = hasDepth, last = it->second;
        return it->second;
    }
    MTLDepthStencilDescriptor* d = [MTLDepthStencilDescriptor new];
    if (hasDepth && dc.get_Z_ENABLE()) {
        d.depthCompareFunction = compare_func((uint32_t)dc.get_Z_FUNC());
        d.depthWriteEnabled = dc.get_Z_WRITE_ENABLE();
    }
    if (hasDepth && dc.get_STENCIL_ENABLE()) {
        LATTE_DB_STENCILREFMASK f;
        LATTE_DB_STENCILREFMASK_BF b;
        uint32_t rf = regs[REGADDR::DB_STENCILREFMASK], rb = regs[REGADDR::DB_STENCILREFMASK_BF];
        memcpy(&f, &rf, 4);
        memcpy(&b, &rb, 4);
        MTLStencilDescriptor* front = [MTLStencilDescriptor new];
        front.stencilCompareFunction = compare_func((uint32_t)dc.get_STENCIL_FUNC_F());
        front.stencilFailureOperation = stencil_op((uint32_t)dc.get_STENCIL_FAIL_F());
        front.depthFailureOperation = stencil_op((uint32_t)dc.get_STENCIL_ZFAIL_F());
        front.depthStencilPassOperation = stencil_op((uint32_t)dc.get_STENCIL_ZPASS_F());
        front.readMask = f.get_STENCILMASK_F();
        front.writeMask = f.get_STENCILWRITEMASK_F();
        d.frontFaceStencil = front;
        if (dc.get_BACK_STENCIL_ENABLE()) {
            MTLStencilDescriptor* back = [MTLStencilDescriptor new];
            back.stencilCompareFunction = compare_func((uint32_t)dc.get_STENCIL_FUNC_B());
            back.stencilFailureOperation = stencil_op((uint32_t)dc.get_STENCIL_FAIL_B());
            back.depthFailureOperation = stencil_op((uint32_t)dc.get_STENCIL_ZFAIL_B());
            back.depthStencilPassOperation = stencil_op((uint32_t)dc.get_STENCIL_ZPASS_B());
            back.readMask = b.get_STENCILMASK_B();
            back.writeMask = b.get_STENCILWRITEMASK_B();
            d.backFaceStencil = back;
        } else {
            d.backFaceStencil = front;
        }
    }
    id<MTLDepthStencilState> s = [R.device newDepthStencilStateWithDescriptor:d];
    g_depth_states[h] = s;
    memcpy(lastKey, key, sizeof key), lastDepth = hasDepth, last = s;
    return s;
}

// ---------------------------------------------------------------- samplers and textures
// bind_stage's trimmed instantiation (rt_trim_on) passes what it binds unretained: the caches that hand them out
// (texture views, samplers, the guest buffers) hold them, and q_texture / q_sampler / q_buffer retain what they
// queue. A strong reference took a retain and a release per object, plus one for each inlined parameter copy
// (0.3 ms a frame of the render thread in a town).
template <bool U> using TexRef = std::conditional_t<U, __unsafe_unretained id<MTLTexture>, __strong id<MTLTexture>>;
template <bool U> using SmpRef = std::conditional_t<U, __unsafe_unretained id<MTLSamplerState>, __strong id<MTLSamplerState>>;
template <bool U> using BufRef = std::conditional_t<U, __unsafe_unretained id<MTLBuffer>, __strong id<MTLBuffer>>;
static std::unordered_map<uint64_t, id<MTLSamplerState>> g_samplers;

static MTLSamplerAddressMode address_mode(uint32_t c) {
    switch (c) {
    case 0: return MTLSamplerAddressModeRepeat;
    case 1: return MTLSamplerAddressModeMirrorRepeat;
    case 2: return MTLSamplerAddressModeClampToEdge;
    case 3: case 5: case 7: return MTLSamplerAddressModeMirrorClampToEdge;
    default: return MTLSamplerAddressModeClampToBorderColor;
    }
}

// enhancement, toggled in game (Graphics menu or N; off by default, WWHD_ANISO=1 starts with it on): 16x anisotropic filtering on
// mipmapped, linearly filtered textures. Sharpens ground and water seen at shallow angles.
static std::atomic<bool> g_aniso{[] { const char* e = getenv("WWHD_ANISO"); return e && atoi(e) != 0; }()};
bool aniso_enabled() { return g_aniso.load(std::memory_order_relaxed); }
void set_aniso(bool v) { g_aniso = v; LOG("[gfx] anisotropic filtering %s", v ? "on" : "off"); }

// allowAniso: the bound texture is a real mipmapped asset (not a buffer the GPU rendered); the game also
// reads its screen-sized lighting/occlusion buffers through mip-filtering samplers, and anisotropy there
// blurs the screen-space effects
// (the cache's own reference, unretained: bind_stage's trimmed path takes it without an autoreleased return)
__attribute__((always_inline)) static inline void* get_sampler_ptr(const uint32_t* w, bool allowAniso) {
    const bool g_aniso_force = allowAniso && aniso_enabled();
    uint64_t h = hash_bytes(w, 12) ^ (g_aniso_force ? 0x5A5A5A5A5A5A5A5Aull : 0);
    auto it = g_samplers.find(h);
    if (it != g_samplers.end()) return (__bridge void*)it->second;
    LATTE_SQ_TEX_SAMPLER_WORD0_0 w0;
    LATTE_SQ_TEX_SAMPLER_WORD1_0 w1;
    memcpy(&w0, &w[0], 4);
    memcpy(&w1, &w[1], 4);
    MTLSamplerDescriptor* d = [MTLSamplerDescriptor new];
    d.sAddressMode = address_mode((uint32_t)w0.get_CLAMP_X());
    d.tAddressMode = address_mode((uint32_t)w0.get_CLAMP_Y());
    d.rAddressMode = address_mode((uint32_t)w0.get_CLAMP_Z());
    // E_XY_FILTER: only POINT (0) and ANISO_POINT (4) are nearest; bilinear/bicubic/aniso-bilinear filter
    auto xy = [](uint32_t f) { return (f == 0 || f == 4) ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear; };
    d.magFilter = xy((uint32_t)w0.get_XY_MAG_FILTER());
    d.minFilter = xy((uint32_t)w0.get_XY_MIN_FILTER());
    uint32_t mip = (uint32_t)w0.get_MIP_FILTER();
    d.mipFilter = mip == 0 ? MTLSamplerMipFilterNotMipmapped : mip == 1 ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterLinear;
    uint32_t aniso = w0.get_MAX_ANISO_RATIO();
    if (aniso) d.maxAnisotropy = std::min(1u << aniso, 16u);
    if (g_aniso_force && mip != 0 && d.minFilter == MTLSamplerMinMagFilterLinear && (uint32_t)w0.get_DEPTH_COMPARE_FUNCTION() == 0)
        d.maxAnisotropy = 16;
    // no LOD bias here: Metal samplers can't apply it, the shader adds it (gfx/sampler_lod_bias.h)
    d.lodMinClamp = w1.get_MIN_LOD() / 64.0f;
    d.lodMaxClamp = w1.get_MAX_LOD() / 64.0f;
    uint32_t border = (uint32_t)w0.get_BORDER_COLOR_TYPE();
    d.borderColor = border == 1 ? MTLSamplerBorderColorOpaqueBlack : border == 2 ? MTLSamplerBorderColorOpaqueWhite
                                                                                  : MTLSamplerBorderColorTransparentBlack;
    uint32_t cmp = (uint32_t)w0.get_DEPTH_COMPARE_FUNCTION();
    if (cmp) d.compareFunction = compare_func(cmp);
    d.supportArgumentBuffers = YES;  // texture bindings 16 and up take their sampler from an argument buffer
    id<MTLSamplerState> s = [R.device newSamplerStateWithDescriptor:d];
    g_samplers[h] = s;
    return (__bridge void*)s;
}
static id<MTLSamplerState> get_sampler(const uint32_t* w, bool allowAniso = false) {
    return (__bridge id<MTLSamplerState>)get_sampler_ptr(w, allowAniso);
}

// the type the translated shader declares for a texture unit of this dimension. Cube maps are declared
// texturecube_array (Cemu's MSL); a plain cube view bound there samples one constant texel on Apple GPUs
// whatever the direction, so the sky light cube came out one flat colour (the orange tint over everything).
static MTLTextureType texture_type_for_dim(Latte::E_DIM dim) {
    switch (dim) {
    case E_DIM::DIM_1D: return MTLTextureType1D;
    case E_DIM::DIM_3D: return MTLTextureType3D;
    case E_DIM::DIM_CUBEMAP: return MTLTextureTypeCubeArray;
    case E_DIM::DIM_1D_ARRAY: return MTLTextureType1DArray;
    case E_DIM::DIM_2D_ARRAY: case E_DIM::DIM_2D_ARRAY_MSAA: return MTLTextureType2DArray;
    default: return MTLTextureType2D;
    }
}

__attribute__((always_inline)) static inline void* null_texture_ptr(MTLTextureType type) {  // (the cache's reference, unretained)
    static std::unordered_map<int, id<MTLTexture>> cache;
    auto it = cache.find((int)type);
    if (it != cache.end()) return (__bridge void*)it->second;
    MTLTextureDescriptor* d = [MTLTextureDescriptor new];
    d.textureType = type;
    d.pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.width = 1;
    d.height = 1;
    d.depth = 1;
    d.arrayLength = 1;
    d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> t = [R.device newTextureWithDescriptor:d];
    uint32_t zero = 0;
    for (NSUInteger i = 0; i < layer_count(t); i++)
        [t replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 slice:i withBytes:&zero bytesPerRow:4 bytesPerImage:4];
    cache[(int)type] = t;
    return (__bridge void*)t;
}
static id<MTLTexture> null_texture(MTLTextureType type) { return (__bridge id<MTLTexture>)null_texture_ptr(type); }

// texture view with the shader's expected type and the resource's component swizzle
// (and the cache view it was made for, so the views of freed surfaces can be dropped alone)
struct HostView { id<MTLTexture> v; TexView* tv; };
static std::unordered_map<uint64_t, HostView> g_views;
void forget_texture_views() {
    g_lookaside_counts.viewClears++;
    g_lookaside_counts.viewsDropped += g_views.size();
    g_views.clear();
}
// the host views of these cache views (about to be deleted); lookaside off: all of them, as before
void forget_texture_views(const std::unordered_set<TexView*>& dying) {
    if (!g_lookaside) return forget_texture_views();
    for (auto it = g_views.begin(); it != g_views.end();)
        if (dying.count(it->second.tv)) {
            it = g_views.erase(it);
            g_lookaside_counts.viewsDropped++;
        } else ++it;
}

// a host view of a cache view: its mips and slices, the requested texture type and the component swizzle
template <bool U = false>  // U: the surface's texture taken unretained (bind_stage's trimmed path)
__attribute__((always_inline)) static inline void* texture_view_ptr(TexView* tv, MTLTextureType type, uint32_t word4) {  // (g_views' reference, unretained)
    Surface* s = tv->tex;
    LATTE_SQ_TEX_RESOURCE_WORD4_N w4;
    memcpy(&w4, &word4, 4);
    uint32_t sel[4] = {(uint32_t)w4.get_DST_SEL_X(), (uint32_t)w4.get_DST_SEL_Y(), (uint32_t)w4.get_DST_SEL_Z(), (uint32_t)w4.get_DST_SEL_W()};
    TexRef<U> base = s->tex;
    uint64_t key = (uint64_t)(uintptr_t)tv * 0x9E3779B97F4A7C15ull ^ (uint64_t)(uintptr_t)(__bridge void*)base ^ ((uint64_t)type << 56) ^
                   ((uint64_t)(sel[0] | sel[1] << 4 | sel[2] << 8 | sel[3] << 12) << 40);
    auto it = g_views.find(key);
    if (it != g_views.end()) return (__bridge void*)it->second.v;
    g_lookaside_counts.viewsMade++;
    static const MTLTextureSwizzle sw[8] = {MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha,
                                            MTLTextureSwizzleZero, MTLTextureSwizzleOne, MTLTextureSwizzleZero, MTLTextureSwizzleZero};
    MTLTextureSwizzleChannels ch = MTLTextureSwizzleChannelsMake(sw[sel[0]], sw[sel[1]], sw[sel[2]], sw[sel[3]]);
    const NSUInteger levels = base.mipmapLevelCount;
    const NSUInteger firstMip = std::min<NSUInteger>(tv->firstMip, levels - 1);
    const NSUInteger numMip = std::max<NSUInteger>(1, std::min<NSUInteger>(tv->numMip, levels - firstMip));
    const NSUInteger layers = layer_count(base);
    NSUInteger firstSlice = base.textureType == MTLTextureType3D ? 0 : std::min<NSUInteger>(tv->firstSlice, layers - 1);
    NSUInteger slices = base.textureType == MTLTextureType3D ? 1 : std::max<NSUInteger>(1, std::min<NSUInteger>(tv->numSlice, layers - firstSlice));
    // what the shader declared vs what the texture is
    if ((type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray) && (slices < 6 || base.textureType == MTLTextureType2D))
        type = slices > 1 ? MTLTextureType2DArray : MTLTextureType2D;
    if (type == MTLTextureTypeCube && slices > 6) slices = 6;
    if (type == MTLTextureTypeCubeArray) slices -= slices % 6;
    if ((type == MTLTextureType2D || type == MTLTextureType1D) && slices > 1) slices = 1;
    if (type == MTLTextureType1D && base.textureType != MTLTextureType1D && base.textureType != MTLTextureType1DArray) type = MTLTextureType2D;
    if (type == MTLTextureType2D && (base.textureType == MTLTextureType1D || base.textureType == MTLTextureType1DArray)) type = MTLTextureType1D;
    if (type == MTLTextureType3D && base.textureType != MTLTextureType3D) { g_views[key] = HostView{nil, tv}; return nullptr; }
    if (base.textureType == MTLTextureType3D && type != MTLTextureType3D) { g_views[key] = HostView{nil, tv}; return nullptr; }
    id<MTLTexture> v;
    if (s->fmt.depth) {
        // depth formats can't be swizzled; samplers read .x
        v = [base newTextureViewWithPixelFormat:base.pixelFormat textureType:type levels:NSMakeRange(firstMip, numMip)
                                         slices:NSMakeRange(firstSlice, slices)];
    } else {
        v = [base newTextureViewWithPixelFormat:base.pixelFormat textureType:type levels:NSMakeRange(firstMip, numMip)
                                         slices:NSMakeRange(firstSlice, slices) swizzle:ch];
    }
    if (!v) {
        static int warned = 0;
        if (warned++ < 10)
            LOG("[gfx] texture view failed: %ux%u pixel %lu type %lu -> %lu (mips %lu+%lu slices %lu+%lu)", s->width, s->height,
                (unsigned long)s->tex.pixelFormat, (unsigned long)base.textureType, (unsigned long)type, (unsigned long)firstMip,
                (unsigned long)numMip, (unsigned long)firstSlice, (unsigned long)slices);
    }
    g_views[key] = HostView{v, tv};
    return (__bridge void*)v;
}
static id<MTLTexture> texture_view(TexView* tv, MTLTextureType type, uint32_t word4) {
    return (__bridge id<MTLTexture>)texture_view_ptr(tv, type, word4);
}

// WWHD_SNAPSHOT=1 copies uniform blocks and small vertex buffers at draw time instead of reading
// guest memory when the GPU runs (costly; the per-core scheduler removed the race it guarded against)
static const bool g_snapshot = getenv("WWHD_SNAPSHOT") != nullptr;

// ---------------------------------------------------------------- per-stage resources
bool ao_hires_enabled() { return false; }  // Wind Waker full-size occlusion depth: no BotW pass
void set_ao_hires(bool) {}

MTLTextureUsage format_view_usage();
void take_pending_clear(MTLRenderPassDescriptor* rp, int colorIndex, id<MTLTexture> tex, uint32_t slice, uint32_t level);


// pixels of the current render target per guest pixel (viewport/scissor/fragment-coordinate scale)
static float g_target_kx = 1.0f, g_target_ky = 1.0f;

// the stream-out write of the draw being bound (set in draw, read by bind_stage)
struct StreamoutDraw {
    bool active = false;
    uint32_t vertsPerInstance = 0;
    id<MTLBuffer> buf = nil;  // GPU-visible guest range the shader writes (sb)
    uint32_t bufBase = 0;     // its first guest address
    sint32 base[4] = {};      // each buffer's write position, bytes from bufBase
};
static StreamoutDraw g_so;
static uint64_t g_streamout_draws = 0, g_streamout_notarget = 0;  // the latter: ran with no render target

// each texture unit's surface as the current draw's preflight found it ([0] vertex, [1] pixel stage)
static TexView* g_unit_tex[2][18];
static bool g_unit_tex_valid[2][18];

// What the current render encoder has bound, so draws skip rebinding what the previous draw left in
// place (each Metal set call costs driver time; most draws rebind the same textures, samplers and
// buffers). Command buffers retain what they reference, so a pointer can't be reused within one.
// Reset whenever a new encoder starts (g_enc_serial).
static uint64_t g_enc_serial = 0;
namespace {
struct BindCache {
    static constexpr int kSlots = 31;
    uint64_t serial = ~0ull;
    const void* pipe = nullptr;
    const void* depthState = nullptr;
    const void* tex[2][kSlots];
    const void* smp[2][16];
    const void* buf[2][kSlots];  // kBytes: bound with set*Bytes, contents in bytes[]
    NSUInteger off[2][kSlots];
    std::vector<uint8_t> bytes[2][kSlots];
};
}  // namespace
static BindCache g_bc;
static const void* const kBytes = (const void*)1;
static inline void bc_sync() {
    if (g_bc.serial == g_enc_serial) return;
    g_bc.serial = g_enc_serial;
    g_bc.pipe = g_bc.depthState = nullptr;
    memset(g_bc.tex, 0, sizeof g_bc.tex);
    memset(g_bc.smp, 0, sizeof g_bc.smp);
    memset(g_bc.buf, 0, sizeof g_bc.buf);
}
// guest_buffer without the autorelease hand-off of its result (R.guest holds the buffers)
static inline void* guest_buffer_raw(uint32_t addr, uint32_t* offset) {
    for (auto& g : R.guest)
        if (addr - g.base < g.size) {
            *offset = addr - g.base;
            return (__bridge void*)g.buf;
        }
    return nullptr;
}
template <bool U = false>
static inline void bc_texture(id<MTLRenderCommandEncoder> enc, bool vertex, TexRef<U> tex, uint32_t i) {
    if (i < BindCache::kSlots) {
        const void* p = (__bridge const void*)tex;
        if (g_bc.tex[!vertex][i] == p) return;
        g_bc.tex[!vertex][i] = p;
    }
    q_texture(vertex, tex, i);
}
template <bool U = false>
static inline void bc_sampler(id<MTLRenderCommandEncoder> enc, bool vertex, SmpRef<U> smp, uint32_t i) {
    if (i < 16) {
        const void* p = (__bridge const void*)smp;
        if (g_bc.smp[!vertex][i] == p) return;
        g_bc.smp[!vertex][i] = p;
    }
    q_sampler(vertex, smp, i);
}
template <bool U = false>
static inline void bc_buffer(id<MTLRenderCommandEncoder> enc, bool vertex, BufRef<U> buf, NSUInteger off, uint32_t i) {
    if (i < BindCache::kSlots) {
        const void* p = (__bridge const void*)buf;
        if (g_bc.buf[!vertex][i] == p) {
            if (g_bc.off[!vertex][i] == off) return;
            g_bc.off[!vertex][i] = off;
            q_buffer_offset(vertex, off, i);
            return;
        }
        g_bc.buf[!vertex][i] = p;
        g_bc.off[!vertex][i] = off;
    }
    q_buffer(vertex, buf, off, i);
}
static inline void bc_bytes(id<MTLRenderCommandEncoder> enc, bool vertex, const void* data, size_t n, uint32_t i) {
    if (i < BindCache::kSlots) {
        auto& last = g_bc.bytes[!vertex][i];
        if (g_bc.buf[!vertex][i] == kBytes && last.size() == n && same_short(last.data(), data, n)) return;
        g_bc.buf[!vertex][i] = kBytes;
        last.assign((const uint8_t*)data, (const uint8_t*)data + n);
    }
    q_bytes(vertex, data, (uint32_t)n, i);
}

// whether shaders add the sampler LOD bias (gfx/sampler_lod_bias.h). WWHD_LOD_BIAS=ab alternates every
// 10 s and logs the process CPU and frame time of each window (an A/B in one run: a fanless Mac's heat
// drifts too much between runs)
static bool lod_bias_on() {
    using namespace gfx::sampler_lod_bias;
    if (mode() != Mode::AB) return mode() == Mode::Shader;
    static std::mutex mu;
    static auto windowStart = std::chrono::steady_clock::now();
    static double cpuStart = 0;
    static uint64_t framesStart = 0;
    static bool on = true;
    std::lock_guard<std::mutex> lk(mu);
    const auto now = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(now - windowStart).count();
    if (secs < 10) return on;
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    const double cpu = ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
    const uint64_t frames = gfx::frames_completed();
    if (cpuStart)
        LOG("[lod-bias-ab] %s: %.0f%% CPU, %.2f ms/frame (%.1f s)", on ? "bias" : "no bias", 100 * (cpu - cpuStart) / secs,
            frames > framesStart ? 1000 * secs / (frames - framesStart) : 0.0, secs);
    on = !on;
    windowStart = now;
    cpuStart = cpu;
    framesStart = frames;
    return on;
}

template <bool U>
static void bind_stage_t(id<MTLRenderCommandEncoder> enc, const uint32_t* regs, Shader* sh, bool vertex, Surface* const* colors) {
    LatteDecompilerShader* dec = sh->dec;
    float texScale[18][2];
    for (auto& t : texScale) t[0] = t[1] = 1.0f;
    auto& rm = dec->resourceMapping;
    uint32_t texBase = vertex ? REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS : REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS;
    uint32_t samplerBase = vertex ? SAMPLER_BASE_INDEX_VERTEX : SAMPLER_BASE_INDEX_PIXEL;

    // textures and samplers
    MTLResourceID extraSamplers[LATTE_NUM_MAX_TEX_UNITS] = {};
    uint32_t extraCount = 0;
    for (sint32 i = 0; i < rm.getTextureCount(); i++) {
        sint32 unit = rm.getRelativeTextureUnitFromRelativeBindingPoint(i);
        if (unit < 0) continue;
        if (!vertex && dec->textureRenderTargetIndex[unit] != 255) continue;  // read through framebuffer fetch
        uint32_t binding = rm.getTextureBaseBindingPoint() + i;
        MTLTextureType type = texture_type_for_dim(dec->textureUnitDim[unit]);
        const uint32_t* tw = &regs[texBase + unit * 7];
        // the draw's texture preflight looked this unit up already (same registers, same draw)
        TexView* tv = unit < 18 && g_unit_tex_valid[vertex ? 0 : 1][unit] ? g_unit_tex[vertex ? 0 : 1][unit]
                                                                         : sampled_texture(tw, dec->textureUsesDepthCompare[unit]);
        Surface* s = tv ? tv->tex : nullptr;
        TexRef<U> tex = nil;
        if constexpr (U) tex = s && s->tex ? (__bridge id<MTLTexture>)texture_view_ptr<true>(tv, type, tw[4]) : nil;
        else tex = s && s->tex ? texture_view(tv, type, tw[4]) : nil;
        if (s && unit < 18) { texScale[unit][0] = s->sx; texScale[unit][1] = s->sy; }
        uint32_t samplerIdx = dec->textureUnitSamplerAssignment[unit];
        if (capturing() && s && (vertex || (s->gpuWritten && s->slices > 1))) capture_full(s);
        // F12 capture: small CPU-written cube maps (the lamps' per-direction range cubes): our texture and the guest bytes
        if (capturing() && s && !s->gpuWritten && s->slices == 6 && s->width <= 8) {
            capture_full(s);
            static std::set<uint32_t> raw;
            if (raw.insert(tw[2] << 8).second) {
                char fn[512];
                snprintf(fn, sizeof fn, "%s/guest_%08X_w0_%08X_w1_%08X_w4_%08X.raw", g_capture_dir.c_str(), tw[2] << 8, tw[0], tw[1], tw[4]);
                if (FILE* f = fopen(fn, "wb")) { fwrite(mem::ptr(tw[2] << 8), 1, 0x800, f); fclose(f); }
            }
        }
        DLOG("[draw]   %s tex%u %08X %ux%u fmt %X gpu=%d view=%d [mips %u+%u of %u, slices %u+%u of %u, dim %u] smp %08X %08X %08X",
             vertex ? "VS" : "PS", unit, tw[2] << 8, s ? s->width : 0, s ? s->height : 0, s ? s->format : 0, s ? s->gpuWritten : -1, tex != nil,
             tv ? tv->firstMip : 0, tv ? tv->numMip : 0, s ? s->mips : 0, tv ? tv->firstSlice : 0, tv ? tv->numSlice : 0, s ? s->slices : 0,
             tv ? tv->dim : 0,
             regs[REGADDR::SQ_TEX_SAMPLER_WORD0_0 + (samplerIdx + samplerBase) * 3],
             regs[REGADDR::SQ_TEX_SAMPLER_WORD0_0 + (samplerIdx + samplerBase) * 3 + 1],
             regs[REGADDR::SQ_TEX_SAMPLER_WORD0_0 + (samplerIdx + samplerBase) * 3 + 2]);
        if (capturing() && s && s->addr == probe_addr()) {  // probed after the draw (the encoder is in use here)
            char what[120];
            snprintf(what, sizeof what, "read by %s %08X tex%u", vertex ? "VS" : "PS", regs[vertex ? mmSQ_PGM_START_VS : mmSQ_PGM_START_PS] << 8, unit);
            g_probe_reads.push_back({s, tv->firstSlice, tv->firstMip, what});
        }
        if constexpr (U) { if (!tex) tex = (__bridge id<MTLTexture>)null_texture_ptr(type); }
        else { if (!tex) tex = null_texture(type); }
        const uint32_t* sw = &regs[REGADDR::SQ_TEX_SAMPLER_WORD0_0 + (samplerIdx + samplerBase) * 3];
        SmpRef<U> smp = nil;
        if constexpr (U) smp = (__bridge id<MTLSamplerState>)get_sampler_ptr(sw, s && !s->gpuWritten && s->mips > 1);
        else smp = get_sampler(sw, s && !s->gpuWritten && s->mips > 1);
        // WWHD_LOD_BIAS_LOG=1: each distinct texture/sampler pair with a LOD bias, once (gfx/sampler_lod_bias.h)
        static const bool logBias = getenv("WWHD_LOD_BIAS_LOG") != nullptr;
        if (logBias && gfx::sampler_lod_bias::raw(sw[1]) != 0) {
            static std::mutex mu;
            static std::unordered_set<uint64_t> seen;
            const uint32_t pgm = regs[vertex ? mmSQ_PGM_START_VS : mmSQ_PGM_START_PS] << 8;
            const uint32_t seenKey[5] = {pgm, (uint32_t)unit, sw[0], sw[1], tw[2]};
            std::lock_guard<std::mutex> lk(mu);
            if (seen.insert(hash_bytes(seenKey, sizeof seenKey)).second)
                LOG("[lod bias] %s %08X tex%u %08X %ux%u fmt %X mips %u smp %08X %08X bias %+.4f%s", vertex ? "VS" : "PS", pgm, unit,
                    tw[2] << 8, s ? s->width : 0, s ? s->height : 0, s ? s->format : 0, s ? s->mips : 0, sw[0], sw[1],
                    gfx::sampler_lod_bias::levels(sw[1]),
                    unit < 18 && dec->uniform.loc_texLodBias[unit] >= 0 ? "" : " (not applied: no filtered sample with a level of detail)");
        }
        if (binding >= MAX_MTL_SAMPLERS) {  // past Metal's 16 sampler slots: the shader reads it from a table
            if (binding - MAX_MTL_SAMPLERS < LATTE_NUM_MAX_TEX_UNITS) extraSamplers[binding - MAX_MTL_SAMPLERS] = smp.gpuResourceID;
            extraCount = std::max<uint32_t>(extraCount, binding - MAX_MTL_SAMPLERS + 1);
            smp = nil;
        }
        bc_texture<U>(enc, vertex, tex, binding);
        if (smp) bc_sampler<U>(enc, vertex, smp, binding);
    }
    if (extraCount) {
        Upload u = upload(extraSamplers, (uint32_t)sizeof extraSamplers);
        bc_buffer(enc, vertex, u.buf, u.offset, MTL_EXTRA_SAMPLER_BUFFER);
    }

    // support buffer (uniform registers, remapped uniforms, helper values)
    if (rm.uniformVarsBufferBindingPoint >= 0) {
        uint32_t size = std::max<uint32_t>(dec->uniform.uniformRangeSize, 16);
        static thread_local std::vector<uint8_t> buf;
        buf.assign((size + 15) & ~15u, 0);
        float* f = (float*)buf.data();
        auto at = [&](sint32 loc) { return f + loc / 4; };
        if (dec->uniform.loc_alphaTestRef >= 0) {
            LATTE_SX_ALPHA_REF ref;
            uint32_t raw = regs[REGADDR::SX_ALPHA_REF];
            memcpy(&ref, &raw, 4);
            *at(dec->uniform.loc_alphaTestRef) = ref.get_ALPHA_TEST_REF();
        }
        if (dec->uniform.loc_pointSize >= 0) {
            float pw = (float)(regs[REGADDR::PA_SU_POINT_SIZE] & 0xFFFF) / 8.0f;
            *at(dec->uniform.loc_pointSize) = (pw == 0 ? 1.0f / 8.0f : pw) * g_target_kx;
        }
        uint32_t aluBase = mmSQ_ALU_CONSTANT0_0 + (vertex ? 0x400 : 0);
        uint32_t blockBase = vertex ? mmSQ_VTX_UNIFORM_BLOCK_START : mmSQ_PS_UNIFORM_BLOCK_START;
        if (dec->uniform.loc_remapped >= 0) {
            uint8_t* dst = (uint8_t*)at(dec->uniform.loc_remapped);
            // the decompiler fills only the list matching the shader's uniform mode
            for (auto& e : dec->list_remappedUniformEntries_register)
                memcpy(dst + e.mappedIndexOffset, &regs[aluBase + e.indexOffset / 4], 16);
            for (auto& g : dec->list_remappedUniformEntries_bufferGroups) {
                uint32_t addr = regs[blockBase + g.kcacheBankIdOffset / 4];
                if (!addr) continue;
                for (auto& e : g.entries) memcpy(dst + e.mappedIndexOffset, mem::ptr(addr + e.indexOffset), 16);
            }
            // F12 capture: the uniforms of vertex shaders that fetch textures (grass, terrain); [arraydraw] draws
            if ((capturing() && ((vertex && dec->textureUnitListCount > 0) ||
                                 ub_dump_program(regs[vertex ? mmSQ_PGM_START_VS : mmSQ_PGM_START_PS] << 8))) ||
                g_log_uniforms) {
                const size_t n = std::min<size_t>((buf.size() - dec->uniform.loc_remapped) / 16, 32);
                std::string l = vertex ? "[draw]   VS remapped:" : "[draw]   PS remapped:";
                char t[96];
                for (size_t i = 0; i < n; i++) {
                    const float* v = (const float*)(dst + i * 16);
                    snprintf(t, sizeof t, " [%zu]%.4g,%.4g,%.4g,%.4g", i, v[0], v[1], v[2], v[3]);
                    l += t;
                }
                if (g_log_uniforms) LOG("%s", l.c_str());
                else DLOG("%s", l.c_str());
            }
        }
        if (dec->uniform.loc_uniformRegister >= 0)
            memcpy(at(dec->uniform.loc_uniformRegister), &regs[aluBase], dec->uniform.count_uniformRegister * 16);
        if (vertex && g_so.active) {  // stream out: write positions (bytes into the guest buffer bound as sb)
            if (dec->uniform.loc_verticesPerInstance >= 0) *(sint32*)at(dec->uniform.loc_verticesPerInstance) = (sint32)g_so.vertsPerInstance;
            for (int b = 0; b < 4; b++)
                if (dec->uniform.loc_streamoutBufferBase[b] >= 0) *(sint32*)at(dec->uniform.loc_streamoutBufferBase[b]) = g_so.base[b];
        }
        if (dec->uniform.loc_windowSpaceToClipSpaceTransform >= 0) {
            float vw = 2.0f * gx2::bitsf(regs[REGADDR::PA_CL_VPORT_XSCALE]);
            float vh = -2.0f * gx2::bitsf(regs[REGADDR::PA_CL_VPORT_YSCALE]);
            float* v = at(dec->uniform.loc_windowSpaceToClipSpaceTransform);
            v[0] = vw != 0 ? 2.0f / vw : 0;
            v[1] = vh != 0 ? 2.0f / vh : 0;
        }
        if (dec->uniform.loc_fragCoordScale >= 0) {
            // the shader sees guest pixel positions
            at(dec->uniform.loc_fragCoordScale)[0] = 1.0f / g_target_kx;
            at(dec->uniform.loc_fragCoordScale)[1] = 1.0f / g_target_ky;
        }
        for (auto& e : dec->uniform.list_ufTexRescale) {
            // integer texel coordinates are guest texels: scale them to the texture as allocated
            bool ok = e.texUnit < 18;
            at(e.uniformLocation)[0] = ok ? texScale[e.texUnit][0] : 1.0f;
            at(e.uniformLocation)[1] = ok ? texScale[e.texUnit][1] : 1.0f;
        }
        // the sampler's LOD bias, which Metal samplers can't apply (gfx/sampler_lod_bias.h), plus the texture
        // detail of Settings > Graphics > View distance on block-compressed textures (BC1-BC5: the game's
        // own textures, not render targets), as the Draw Distance pack's overwriteRelativeLodBias
        const float detail = mods::distance::texture_bias();
        for (int t = 0, on = -1; t < 18; t++) {
            if (dec->uniform.loc_texLodBias[t] < 0) continue;
            if (on < 0) on = lod_bias_on();
            const uint32_t samplerIdx = dec->textureUnitSamplerAssignment[t];
            const bool add = on && samplerIdx < 18;
            float b = add ? gfx::sampler_lod_bias::host(regs[REGADDR::SQ_TEX_SAMPLER_WORD0_0 + (samplerIdx + samplerBase) * 3 + 1]) : 0.0f;
            if (detail != 0.0f && on) {
                const uint32_t fmt = regs[texBase + t * 7 + 1] >> 26;  // SQ_TEX_RESOURCE_WORD1 DATA_FORMAT
                if (fmt >= 0x31 && fmt <= 0x35)
                    b = std::clamp(b + detail, gfx::sampler_lod_bias::kHostMin, gfx::sampler_lod_bias::kHostMax);
            }
            *at(dec->uniform.loc_texLodBias[t]) = b;
        }
        for (int t = 0; t < 18; t++) {
            if (dec->uniform.loc_framebufferFetchSize[t] < 0) continue;
            sint32* sz = (sint32*)at(dec->uniform.loc_framebufferFetchSize[t]);
            sz[0] = (regs[REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS + t * 7] >> 19) + 1;
            sz[1] = (regs[REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS + t * 7 + 1] & 0x1FFF) + 1;
        }
        if (buf.size() <= 4096) {
            bc_bytes(enc, vertex, buf.data(), buf.size(), rm.uniformVarsBufferBindingPoint);
        } else {
            Upload u = upload(buf.data(), (uint32_t)buf.size());
            bc_buffer(enc, vertex, u.buf, u.offset, rm.uniformVarsBufferBindingPoint);
        }
    }

    if (vertex && g_so.active && rm.tfStorageBindingPoint >= 0 && g_so.buf)
        bc_buffer(enc, true, g_so.buf, 0, rm.tfStorageBindingPoint);

    // uniform blocks: snapshot at draw time. Our GPU runs a frame after the CPU built it, and games
    // rewrite uniform memory between draws, so binding guest memory directly shows later values.
    uint32_t blockBase = vertex ? mmSQ_VTX_UNIFORM_BLOCK_START : mmSQ_PS_UNIFORM_BLOCK_START;
    for (int i = 0; i < 16; i++) {
        sint32 binding = rm.uniformBuffersBindingPoint[i];
        if (binding < 0) continue;
        uint32_t addr = regs[blockBase + i * 7];
        uint32_t size = std::min<uint32_t>(regs[blockBase + i * 7 + 1] + 1, 0x10000);
        uint32_t off = 0;
        BufRef<U> gb = nil;
        if constexpr (U) gb = addr ? (__bridge id<MTLBuffer>)guest_buffer_raw(addr, &off) : nil;
        else gb = addr ? guest_buffer(addr, &off) : nil;
        DLOG("[draw]   %s ub%d %08X size %X", vertex ? "VS" : "PS", i, addr, size);
        if (!gb) continue;
        // capture: the contents of the blocks of some programs (WWHD_UB_DUMP=<program address>[,...], e.g. 3C599B00)
        if (log_this_frame() && ub_dump_program(regs[vertex ? mmSQ_PGM_START_VS : mmSQ_PGM_START_PS] << 8)) {
            const uint32_t* w = (const uint32_t*)mem::ptr(addr);
            std::string line;
            char b[48];
            for (uint32_t k = 0; k < std::min<uint32_t>(size / 4, 1024); k++) {
                uint32_t v = w[k];  // uniform blocks are stored little-endian (the game swaps them for GX2)
                float f;
                memcpy(&f, &v, 4);
                snprintf(b, sizeof b, "%s%g", k % 4 ? "," : (k ? " | " : ""), f);
                line += b;
            }
            DLOG("[draw]     ub%d data: %s", i, line.c_str());
        }
        if (g_snapshot) {
            Upload u = upload(mem::ptr(addr), size);
            bc_buffer(enc, vertex, u.buf, u.offset, binding);
        } else {
            bc_buffer<U>(enc, vertex, gb, off, binding);
        }
    }
}
static void bind_stage(id<MTLRenderCommandEncoder> enc, const uint32_t* regs, Shader* sh, bool vertex, Surface* const* colors) {
    if (rt_trim_on()) bind_stage_t<true>(enc, regs, sh, vertex, colors);
    else bind_stage_t<false>(enc, regs, sh, vertex, colors);
}

// ---------------------------------------------------------------- render pass
std::atomic<uint64_t> g_pass_stats[4];  // passes, bytes loaded+stored, reopened passes, their bytes
std::atomic<uint64_t> g_pass_stats_merged{0};
// why passes end: 0 ended by something else (copy, upload, clear, flush), 1 same targets other slice,
// 2 draw needs more targets, 3 different depth, 4 draw samples an attached target, 5 other targets; 6 passes with <=1 draw
std::atomic<uint64_t> g_pass_why[7];
static uint64_t g_pass_first_draw = 0;  // draws kept in a pass whose targets are a superset of theirs
static int g_open_why = 0;  // why the pass before the one being opened ended (g_pass_why index; [pass] dump)
// WWHD_GPU_PASS_TIMES=<frame>: GPU time of every render pass of that frame (Metal timestamp
// counters at the pass's start of vertex and end of fragment work), logged most expensive first
static id<MTLCounterSampleBuffer> g_pt_buf = nil;
static std::vector<std::string> g_pt_desc;
static std::vector<uint64_t> g_pt_draws;
// WWHD_GPU_PASS_TIMES=auto: the frame after a slow one (over 40 ms) is timed, from frame 1500 on,
// up to 5 times, 300+ frames apart (pass_timing_arm, from swap)
static uint64_t g_pt_auto_frame = 0;
static uint64_t g_pt_frame() {
    static const char* e = getenv("WWHD_GPU_PASS_TIMES");
    static const uint64_t f = e && strcmp(e, "auto") && strcmp(e, "every") ? strtoull(e, nullptr, 10) : 0;
    return f ? f : g_pt_auto_frame;
}
static bool pass_timing_on() { return g_pt_frame() && R.frame == g_pt_frame(); }
void pass_timing_arm(double lastFrameMs) {
    static const bool autoMode = getenv("WWHD_GPU_PASS_TIMES") && !strcmp(getenv("WWHD_GPU_PASS_TIMES"), "auto");
    // WWHD_GPU_PASS_TIMES=every: one frame timed every 600 frames from frame 1500, up to 10 times,
    // each with its [pass] dump (pass_dump_on), to see where GPU time goes in ordinary play
    static const bool everyMode = getenv("WWHD_GPU_PASS_TIMES") && !strcmp(getenv("WWHD_GPU_PASS_TIMES"), "every");
    static int armed = 0;
    if (everyMode) {
        if (armed >= 10 || R.frame < 1500 || R.frame % 600) return;
        g_pt_auto_frame = R.frame + 1;
        armed++;
        LOG("[gputime] timing frame %llu (every 600 frames)", (unsigned long long)g_pt_auto_frame);
        return;
    }
    if (!autoMode || armed >= 5 || R.frame < 1500 || lastFrameMs < 40) return;
    if (g_pt_auto_frame && R.frame < g_pt_auto_frame + 300) return;
    g_pt_auto_frame = R.frame + 1;
    armed++;
    LOG("[gputime] timing frame %llu (frame %llu took %.1f ms)", (unsigned long long)g_pt_auto_frame, (unsigned long long)R.frame, lastFrameMs);
}
static std::vector<uint8_t> g_pt_blit;  // 1: a blit encoder (only samples 4i+2, 4i+3 are written)
static std::vector<const Shader*> g_pt_shader;  // the first draw's pixel shader (render passes from draws)
static bool pass_timing_buffer() {
    if (!g_pt_buf) {
        if (![R.device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) { LOG("[gputime] no stage-boundary counters"); return false; }
        id<MTLCounterSet> ts = nil;
        for (id<MTLCounterSet> cs in R.device.counterSets)
            if ([cs.name isEqualToString:MTLCommonCounterSetTimestamp]) ts = cs;
        if (!ts) { LOG("[gputime] no timestamp counter set"); return false; }
        MTLCounterSampleBufferDescriptor* d = [MTLCounterSampleBufferDescriptor new];
        d.counterSet = ts;
        d.sampleCount = 4096;
        d.storageMode = MTLStorageModeShared;
        NSError* err = nil;
        g_pt_buf = [R.device newCounterSampleBufferWithDescriptor:d error:&err];
        if (!g_pt_buf) { LOG("[gputime] sample buffer: %s", err.localizedDescription.UTF8String); return false; }
    }
    return 4 * g_pt_desc.size() + 3 < 4096;
}
static void pass_timing_attach(MTLRenderPassDescriptor* rp, const std::string& desc) {
    if (!pass_timing_buffer()) return;
    const size_t i = g_pt_desc.size();
    rp.sampleBufferAttachments[0].sampleBuffer = g_pt_buf;
    rp.sampleBufferAttachments[0].startOfVertexSampleIndex = 4 * i;
    rp.sampleBufferAttachments[0].endOfVertexSampleIndex = 4 * i + 1;
    rp.sampleBufferAttachments[0].startOfFragmentSampleIndex = 4 * i + 2;
    rp.sampleBufferAttachments[0].endOfFragmentSampleIndex = 4 * i + 3;
    g_pt_desc.push_back(desc);
    g_pt_draws.push_back(R.drawCount);
    g_pt_blit.push_back(0);
    g_pt_shader.push_back(nullptr);
}
// the other GPU work of a timed frame: blits (copies, mip chains, readbacks) and render passes outside draws
id<MTLBlitCommandEncoder> timed_blit_encoder(const char* file, int line) {
    if (!pass_timing_on() || !pass_timing_buffer()) return [command_buffer() blitCommandEncoder];
    const size_t i = g_pt_desc.size();
    MTLBlitPassDescriptor* bp = [MTLBlitPassDescriptor blitPassDescriptor];
    bp.sampleBufferAttachments[0].sampleBuffer = g_pt_buf;
    bp.sampleBufferAttachments[0].startOfEncoderSampleIndex = 4 * i + 2;
    bp.sampleBufferAttachments[0].endOfEncoderSampleIndex = 4 * i + 3;
    char b[96];
    snprintf(b, sizeof b, "blit %s:%d", file, line);
    g_pt_desc.push_back(b);
    g_pt_draws.push_back(R.drawCount);
    g_pt_blit.push_back(1);
    g_pt_shader.push_back(nullptr);
    return [command_buffer() blitCommandEncoderWithDescriptor:bp];
}
void time_render_pass(MTLRenderPassDescriptor* rp, const char* file, int line) {
    if (!pass_timing_on()) return;
    char b[96];
    snprintf(b, sizeof b, "pass %s:%d", file, line);
    pass_timing_attach(rp, b);
}
// swap(), at the end of the timed frame: report once its command buffers have completed
void pass_timing_end_frame(id<MTLCommandBuffer> last) {
    if (!pass_timing_on() || !g_pt_buf || g_pt_desc.empty()) return;
    auto desc = g_pt_desc;
    auto shaders = g_pt_shader;
    struct Clear { ~Clear() { g_pt_desc.clear(); g_pt_draws.clear(); g_pt_blit.clear(); g_pt_shader.clear(); } } clearAfter;
    auto draws = g_pt_draws;
    auto blit = g_pt_blit;
    draws.push_back(R.drawCount);
    id<MTLCounterSampleBuffer> buf = g_pt_buf;
    [last addCompletedHandler:^(id<MTLCommandBuffer>) {
        NSData* data = [buf resolveCounterRange:NSMakeRange(0, 4 * desc.size())];
        if (!data) { LOG("[gputime] resolve failed"); return; }
        const MTLCounterResultTimestamp* t = (const MTLCounterResultTimestamp*)data.bytes;
        struct Row { double vs, fs; size_t i; };
        std::vector<Row> rows;
        double tv = 0, tf = 0;
        uint64_t first = ~0ull, lastEnd = 0;
        auto span = [&](uint64_t a, uint64_t b) { return (a == MTLCounterErrorValue || b == MTLCounterErrorValue || b < a) ? 0.0 : (b - a) / 1e6; };
        for (size_t i = 0; i < desc.size(); i++) {
            const uint64_t* x = &t[4 * i].timestamp;
            double vs = blit[i] ? 0.0 : span(x[0], x[1]), fs = span(x[2], x[3]);  // Apple GPUs: nanoseconds
            tv += vs;
            tf += fs;
            for (int k = blit[i] ? 2 : 0; k < 4; k++)
                if (x[k] != MTLCounterErrorValue && x[k]) { first = std::min(first, x[k]); lastEnd = std::max(lastEnd, x[k]); }
            rows.push_back({vs, fs, i});
        }
        // time with no pass's vertex or fragment work running (the union of all spans vs first to last),
        // and the largest such gaps, named by the pass that ends them
        struct Iv { uint64_t a, b; size_t i; };
        std::vector<Iv> iv;
        for (size_t i = 0; i < desc.size(); i++) {
            const uint64_t* x = &t[4 * i].timestamp;
            for (int k = blit[i] ? 2 : 0; k < 4; k += 2)
                if (x[k] != MTLCounterErrorValue && x[k + 1] != MTLCounterErrorValue && x[k] && x[k + 1] >= x[k]) iv.push_back({x[k], x[k + 1], i});
        }
        std::sort(iv.begin(), iv.end(), [](const Iv& a, const Iv& b) { return a.a < b.a; });
        struct Gap { double ms; size_t before, after; };
        std::vector<Gap> gaps;
        double covered = 0;
        uint64_t curA = 0, curB = 0;
        size_t curI = 0;
        for (auto& v : iv) {
            if (!curB) { curA = v.a; curB = v.b; curI = v.i; continue; }
            if (v.a > curB) {
                covered += (curB - curA) / 1e6;
                gaps.push_back({(v.a - curB) / 1e6, curI, v.i});
                curA = v.a;
                curB = v.b;
            } else if (v.b > curB) curB = v.b;
            curI = v.b >= curB ? v.i : curI;
        }
        if (curB) covered += (curB - curA) / 1e6;
        double idle = 0;
        for (auto& g : gaps) idle += g.ms;
        std::sort(gaps.begin(), gaps.end(), [](const Gap& a, const Gap& b) { return a.ms > b.ms; });
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.fs + a.vs > b.fs + b.vs; });
        LOG("[gputime] %zu passes: vertex %.2f ms, fragment %.2f ms summed; %.2f ms first to last timestamp; passes running %.2f ms, "
            "no pass running %.2f ms in %zu gaps", desc.size(), tv, tf, (lastEnd - first) / 1e6, covered, idle, gaps.size());
        for (size_t k = 0; k < gaps.size() && k < 12; k++)
            LOG("[gputime] gap %.2f ms between #%zu (%llu draws) and #%zu (%llu draws %s)", gaps[k].ms, gaps[k].before,
                (unsigned long long)(draws[gaps[k].before + 1] - draws[gaps[k].before]), gaps[k].after,
                (unsigned long long)(draws[gaps[k].after + 1] - draws[gaps[k].after]), desc[gaps[k].after].c_str());
        for (size_t k = 0; k < rows.size() && k < 30; k++) {
            LOG("[gputime] vs %6.2f fs %6.2f ms  #%-3zu %4llu draws  %s", rows[k].vs, rows[k].fs, rows[k].i,
                (unsigned long long)(draws[rows[k].i + 1] - draws[rows[k].i]), desc[rows[k].i].c_str());
            // the pixel shader of an expensive pass, for reading
            const Shader* sh = rows[k].i < shaders.size() ? shaders[rows[k].i] : nullptr;
            if (rows[k].fs >= 1.0 && sh && sh->dec && sh->dec->strBuf_shaderSource) {
                char name[96];
                snprintf(name, sizeof name, "build/slow_ps_%016llx.metal", (unsigned long long)sh->key);
                if (FILE* f = fopen(name, "w")) { fputs(sh->dec->strBuf_shaderSource->c_str(), f); fclose(f); }
            }
        }
    }];
}

// debug: WWHD_PASS_DUMP=<frame> logs every render pass and clear of that frame ([pass])
static uint64_t g_pass_dump_draws = 0;
bool pass_dump_on() {
    static const uint64_t f = getenv("WWHD_PASS_DUMP") ? strtoull(getenv("WWHD_PASS_DUMP"), nullptr, 10) : 0;
    static const bool every = getenv("WWHD_GPU_PASS_TIMES") && !strcmp(getenv("WWHD_GPU_PASS_TIMES"), "every");
    return (f && R.frame == f) || (every && g_pt_auto_frame && R.frame == g_pt_auto_frame);
}
// Merging: a draw whose colour targets are a subset of the open pass's (same slots and slices), with
// the same depth or none, stays in that pass; the attachments it does not target get a zero write
// mask (g_target_mask_clear) and, without depth, the depth test is off. Saves reloading and storing
// every attachment: BotW's G-buffer (4 colour targets + depth) switches its 4th target on and off
// between draws, ~180 MiB per reopened pass at 2x. Not when the draw samples one of the extra
// attachments (reading an attached texture). WWHD_NO_PASS_MERGE=1 turns it off.
static uint32_t g_pt_ps = 0;  // pixel shader of the draw being set up (pass timing)
static Shader* g_pt_ps_shader = nullptr;
static Surface* const* g_draw_sampled = nullptr;  // surfaces the draw being set up samples
static int g_draw_sampled_n = 0;
static void occl_attach(MTLRenderPassDescriptor* rp);
static void occl_new_encoder();
static bool ensure_pass(Surface* const* colors, const uint32_t* colorSlices, const uint32_t* colorMips, Surface* depth, uint32_t depthSlice,
                        uint32_t depthMip, bool noAttachments = false) {
    g_target_mask_clear = 0;
    if (enc_pass_open()) {
        bool same = R.passDepth == depth && (!depth || (R.passDepthSlice == depthSlice && R.passDepthMip == depthMip));
        for (int i = 0; i < 8 && same; i++)
            same = R.passColor[i] == colors[i] && (!colors[i] || (R.passColorSlice[i] == colorSlices[i] && R.passColorMip[i] == colorMips[i]));
        if (same) return true;
        static const bool merge = !(getenv("WWHD_NO_PASS_MERGE") && atoi(getenv("WWHD_NO_PASS_MERGE")));
        bool subset = merge && !noAttachments &&
                      (R.passDepth == depth ? (!depth || (R.passDepthSlice == depthSlice && R.passDepthMip == depthMip)) : !depth);
        bool any = false;
        uint32_t clear = 0;
        for (int i = 0; i < 8 && subset; i++) {
            if (colors[i]) {
                subset = R.passColor[i] == colors[i] && R.passColorSlice[i] == colorSlices[i] && R.passColorMip[i] == colorMips[i];
                any = true;
            } else if (R.passColor[i]) {
                clear |= 0xFu << (4 * i);
                for (int k = 0; k < g_draw_sampled_n && subset; k++) subset = g_draw_sampled[k] != R.passColor[i];
            }
        }
        if (subset && !depth && R.passDepth)
            for (int k = 0; k < g_draw_sampled_n && subset; k++) subset = g_draw_sampled[k] != R.passDepth;
        if (subset && (any || depth)) {
            g_target_mask_clear = clear;
            g_pass_stats_merged++;
            return true;
        }
        // why the open pass could not take this draw (logged every 300 frames with the pass counts)
        bool sameSurfaces = R.passDepth == depth, superset = true, sampled = false, sharesAny = R.passDepth && R.passDepth == depth;
        for (int i = 0; i < 8; i++) {
            sameSurfaces = sameSurfaces && R.passColor[i] == colors[i];
            if (colors[i] && R.passColor[i] != colors[i]) superset = superset && !R.passColor[i];
            if (colors[i] && R.passColor[i] == colors[i]) sharesAny = true;
            for (int k = 0; k < g_draw_sampled_n; k++) sampled = sampled || (R.passColor[i] && g_draw_sampled[k] == R.passColor[i]);
        }
        for (int k = 0; k < g_draw_sampled_n; k++) sampled = sampled || (R.passDepth && g_draw_sampled[k] == R.passDepth);
        const int why = sameSurfaces ? 1 : !sharesAny ? 5 : sampled ? 4 : R.passDepth != depth ? 3 : superset ? 2 : 5;
        g_pass_why[why]++;
        g_open_why = why;
    } else {
        g_pass_why[0]++;
        g_open_why = 0;
    }
    if (enc_pass_open() && R.drawCount - g_pass_first_draw <= 1) g_pass_why[6]++;
    g_pass_first_draw = R.drawCount;
    q_end_pass();
    // stats: passes per frame, the attachment bytes each loads and stores, and how many reopen the
    // same targets as the pass before (it was ended by something else: an upload, a copy, a clear)
    {
        static Surface* lastC[8];
        static Surface* lastD;
        bool reopen = lastD == depth;
        for (int i = 0; i < 8; i++) reopen = reopen && lastC[i] == colors[i];
        uint64_t bytes = 0;
        for (int i = 0; i < 8; i++)
            if (colors[i] && colors[i]->tex) { bytes += (uint64_t)colors[i]->tex.width * colors[i]->tex.height * colors[i]->fmt.hostBytesPerBlock; }
        if (depth && depth->tex) bytes += (uint64_t)depth->tex.width * depth->tex.height * 5;
        if (pass_dump_on()) {
            char b[400];
            static const char* const whyName[] = {"other work", "slice change", "more targets", "other depth", "sampling an attached target", "other targets"};
            int n = snprintf(b, sizeof b, "[pass] draw pass (prev had %llu draws, ended by %s) PS %08X:", (unsigned long long)(R.drawCount - g_pass_dump_draws),
                             whyName[g_open_why], g_pt_ps);
            for (int i = 0; i < 8; i++)
                if (colors[i] && colors[i]->tex)
                    n += snprintf(b + n, sizeof b - n, " C%d %08X %lux%lu f%X", i, colors[i]->addr, (unsigned long)colors[i]->tex.width,
                                  (unsigned long)colors[i]->tex.height, colors[i]->format);
            if (depth && depth->tex)
                n += snprintf(b + n, sizeof b - n, " D %08X %lux%lu f%X", depth->addr, (unsigned long)depth->tex.width,
                              (unsigned long)depth->tex.height, depth->format);
            if (reopen) n += snprintf(b + n, sizeof b - n, " REOPEN");
            LOG("%s", b);
            g_pass_dump_draws = R.drawCount;
        }
        g_pass_stats[0]++;
        g_pass_stats[1] += bytes * 2;
        if (reopen) { g_pass_stats[2]++; g_pass_stats[3] += bytes * 2; }
        for (int i = 0; i < 8; i++) lastC[i] = colors[i];
        lastD = depth;
    }
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    bool any = false;
    for (int i = 0; i < 8; i++) {
        if (!colors[i]) continue;
        rp.colorAttachments[i].texture = colors[i]->tex;
        rp.colorAttachments[i].level = colorMips[i];
        // a volume's slice is a depth plane
        if (colors[i]->tex.textureType == MTLTextureType3D) rp.colorAttachments[i].depthPlane = colorSlices[i];
        else rp.colorAttachments[i].slice = colorSlices[i];
        rp.colorAttachments[i].loadAction = MTLLoadActionLoad;
        rp.colorAttachments[i].storeAction = MTLStoreActionStore;
        take_pending_clear(rp, i, colors[i]->tex, colorSlices[i], colorMips[i]);
        mark_gpu_written(colors[i], colorSlices[i], colorMips[i]);
        any = true;
    }
    if (depth) {
        rp.depthAttachment.texture = depth->tex;
        rp.depthAttachment.slice = depthSlice;
        rp.depthAttachment.level = depthMip;
        rp.depthAttachment.loadAction = MTLLoadActionLoad;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        if (depth->fmt.stencil) {
            rp.stencilAttachment.texture = depth->tex;
            rp.stencilAttachment.slice = depthSlice;
            rp.stencilAttachment.level = depthMip;
            rp.stencilAttachment.loadAction = MTLLoadActionLoad;
            rp.stencilAttachment.storeAction = MTLStoreActionStore;
        }
        take_pending_clear(rp, -1, depth->tex, depthSlice, depthMip);
        mark_gpu_written(depth, depthSlice, depthMip);
        any = true;
    }
    if (!any) {
        if (!noAttachments) return false;
        // a stream-out pass with rasterization off: only the vertex stage runs, nothing is attached
        rp.renderTargetWidth = 1;
        rp.renderTargetHeight = 1;
        rp.defaultRasterSampleCount = 1;
    }
    if (pass_timing_on()) {
        char b[300];
        int n = 0;
        b[0] = 0;
        for (int i = 0; i < 8; i++)
            if (colors[i] && colors[i]->tex)
                n += snprintf(b + n, sizeof b - n, "C%d %lux%lu f%X ", i, (unsigned long)colors[i]->tex.width,
                              (unsigned long)colors[i]->tex.height, colors[i]->format);
        if (depth && depth->tex)
            n += snprintf(b + n, sizeof b - n, "D %lux%lu f%X ", (unsigned long)depth->tex.width, (unsigned long)depth->tex.height, depth->format);
        // the first draw's pixel shader and what it samples
        n += snprintf(b + n, sizeof b - n, "| PS %08X", g_pt_ps);
        for (int k = 0; k < g_draw_sampled_n && k < 4 && n < (int)sizeof b - 40; k++)
            if (g_draw_sampled[k] && g_draw_sampled[k]->tex)
                n += snprintf(b + n, sizeof b - n, " in %lux%lu f%X", (unsigned long)g_draw_sampled[k]->tex.width,
                              (unsigned long)g_draw_sampled[k]->tex.height, g_draw_sampled[k]->format);
        pass_timing_attach(rp, b);
        if (!g_pt_shader.empty()) g_pt_shader.back() = g_pt_ps_shader;
    }
    occl_attach(rp);
    q_begin_pass(rp);
    g_enc_serial++;
    occl_new_encoder();
    for (int i = 0; i < 8; i++) {
        R.passColor[i] = colors[i];
        R.passColorSlice[i] = colorSlices[i];
        R.passColorMip[i] = colorMips[i];
    }
    R.passDepth = depth;
    R.passDepthSlice = depthSlice;
    R.passDepthMip = depthMip;
    return enc_pass_open();
}

// ---------------------------------------------------------------- indices
// Converts guest indices (possibly big-endian, possibly a primitive type Metal lacks)
// into a 32-bit little-endian index list. Returns the Metal primitive type.
// one pass into a presized buffer; the index format is resolved once per draw, not per index
template <class Idx>
static bool expand_indices(uint32_t prim, uint32_t count, bool indexed, Idx idx, std::vector<uint32_t>& out,
                           MTLPrimitiveType& type) {
    out.clear();
    uint32_t* o;
    switch (prim) {
    case 1: type = MTLPrimitiveTypePoint; break;
    case 2: type = MTLPrimitiveTypeLine; break;
    case 3: type = MTLPrimitiveTypeLineStrip; break;
    case 4: type = MTLPrimitiveTypeTriangle; break;
    case 6: type = MTLPrimitiveTypeTriangleStrip; break;
    case 5:  // triangle fan -> list
        type = MTLPrimitiveTypeTriangle;
        out.resize(count > 2 ? size_t(count - 2) * 3 : 0);
        o = out.data();
        for (uint32_t i = 2; i < count; i++) { *o++ = idx(0); *o++ = idx(i - 1); *o++ = idx(i); }
        return true;
    case 0x13:  // quads -> list
        type = MTLPrimitiveTypeTriangle;
        out.resize(size_t(count / 4) * 6);
        o = out.data();
        for (uint32_t q = 0; q + 3 < count; q += 4) {
            uint32_t a = idx(q), b = idx(q + 1), c = idx(q + 2), d = idx(q + 3);
            *o++ = a; *o++ = b; *o++ = c; *o++ = a; *o++ = c; *o++ = d;
        }
        return true;
    case 0x14:  // quad strip -> list
        type = MTLPrimitiveTypeTriangle;
        out.resize(count >= 4 ? size_t((count - 4) / 2 + 1) * 6 : 0);
        o = out.data();
        for (uint32_t q = 0; q + 3 < count; q += 2) {
            uint32_t a = idx(q), b = idx(q + 1), c = idx(q + 2), d = idx(q + 3);
            *o++ = a; *o++ = b; *o++ = d; *o++ = a; *o++ = d; *o++ = c;
        }
        return true;
    case 0x12:  // line loop
        type = MTLPrimitiveTypeLineStrip;
        out.resize(count ? count + 1 : 0);
        for (uint32_t i = 0; i < count; i++) out[i] = idx(i);
        if (count) out[count] = idx(0);
        return true;
    default:
        return false;  // rects and adjacency primitives: not supported yet
    }
    if (indexed) {
        out.resize(count);
        for (uint32_t i = 0; i < count; i++) out[i] = idx(i);
    }
    return true;
}

static bool build_indices(uint32_t prim, uint32_t count, uint32_t indexType, uint32_t indexAddr, std::vector<uint32_t>& out,
                          MTLPrimitiveType& type) {
    if (!indexAddr) return expand_indices(prim, count, false, [](uint32_t i) { return i; }, out, type);
    const uint8_t* p = render::g_host_indices ? render::g_host_indices : mem::ptr(indexAddr);  // (an index run's copy)
    switch (indexType) {
    case 0: return expand_indices(prim, count, true, [p](uint32_t i) -> uint32_t { return ((const uint16_t*)p)[i]; }, out, type);
    case 1: return expand_indices(prim, count, true, [p](uint32_t i) -> uint32_t { return ((const uint32_t*)p)[i]; }, out, type);
    case 9:
        return expand_indices(prim, count, true, [p](uint32_t i) { uint32_t v; memcpy(&v, p + 4 * i, 4); return __builtin_bswap32(v); },
                              out, type);
    default:  // 4 and anything else: big-endian 16-bit
        return expand_indices(prim, count, true, [p](uint32_t i) -> uint32_t { uint16_t v; memcpy(&v, p + 2 * i, 2); return __builtin_bswap16(v); },
                              out, type);
    }
}

// ---------------------------------------------------------------- draw

// ---------------------------------------------------------------- what the launch costs
// The shader cache replay and the background build of its pipelines are the work of the first
// minute after a launch: the log says how long they took and what the process spent meanwhile
// (CPU time and, where the system reports it, energy), and the same for the first 60 and 120 s,
// which compare across builds whatever the queue's length.
namespace {
struct Cost {
    double wall_ms = 0, cpu_s = 0;
    uint64_t energy_nj = 0;  // 0: not reported
};
Cost cost_now() {
    Cost c;
    c.wall_ms = now_ms();
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    c.cpu_s = ru.ru_utime.tv_sec + ru.ru_stime.tv_sec + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
    rusage_info_v6 ri{};
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V6, (rusage_info_t*)&ri) == 0) c.energy_nj = ri.ri_energy_nj;
    return c;
}
const double g_process_start_ms = now_ms();  // (static initialization: the process's start, near enough)
struct LaunchStats {
    Cost at_replay;        // when the cache replay began (the first draw)
    double replay_ms = 0;
    int windows = 0;       // fixed windows reported so far
} g_launch_stats;
std::string cost_since(const Cost& a) {
    const Cost b = cost_now();
    const double secs = (b.wall_ms - a.wall_ms) / 1000.0;
    char buf[160];
    int n = snprintf(buf, sizeof buf, "process CPU %.1f s (%.0f %% of a core)", b.cpu_s - a.cpu_s,
                     secs > 0 ? 100.0 * (b.cpu_s - a.cpu_s) / secs : 0.0);
    if (b.energy_nj > a.energy_nj && a.energy_nj)
        snprintf(buf + n, sizeof buf - n, ", energy %.1f J (%.2f W)", (b.energy_nj - a.energy_nj) / 1e9,
                 secs > 0 ? (b.energy_nj - a.energy_nj) / 1e9 / secs : 0.0);
    return buf;
}
}  // namespace

// ---------------------------------------------------------------- persistent shader cache
// Every newly translated shader and every new pipeline is appended to a recipe file: the shader
// microcode plus the register state that shaped its translation. At startup the recipes are
// replayed, so shaders and pipelines are ready before the game asks for them (macOS keeps the
// compiled Metal code in its own cache, so the replay is fast after the first time).
// WWHD_SHADER_CACHE=<file> overrides the location, WWHD_SHADER_CACHE=0 disables it.
namespace {
constexpr uint32_t kRecShader = 1, kRecPipeline = 2;
FILE* g_cache_out = nullptr;
bool g_cache_replaying = false;
bool g_cache_disabled = false;
bool g_cache_report = false;  // `wwhd --shader-cache-report`: replay and count only (nothing compiled or written)

struct PipelineRecipe {
    uint64_t vsKey, psKey, fsKey;
    TargetFormats tf;
    uint32_t blend[8], colorControl, targetMask, strides[16];
    uint32_t reserved;  // 0 (the struct's tail padding, which older records wrote as it came)
};
static_assert(sizeof(PipelineRecipe) == 168, "PipelineRecipe is a record of the shader cache file");
// A recipe names the buffers its fetch shader reads by their stride bits only: the rest of those
// words and the other buffers' words (stale bindings) change nothing about the pipeline, and
// recipes that differ only there are one pipeline. WWHD_WIDE_FETCH_KEYS=1 keeps every word.
void recipe_strides(PipelineRecipe& r, const uint32_t* words, const LatteFetchShader* fs) {
    const uint32_t buffers = wide_fetch_keys() ? 0xFFFF : fetch_buffers(fs);
    for (uint32_t b = 0; b < 16; b++)
        r.strides[b] = wide_fetch_keys() ? words[b] : buffers & (1u << b) ? words[b] & (0xFFFFu << 11) : 0;
}
std::vector<PipelineRecipe> g_pending_pipelines;
FILE* g_report_dump = nullptr;  // --shader-cache-report with WWHD_REPORT_DUMP=FILE: the keys, to compare with --prepare-shaders'
// hashes of the pipeline recipes already in the cache file or head start, so a pipeline the game asks
// for before its queued recipe is built isn't appended again
std::unordered_set<uint64_t> g_known_pipelines;

std::string cache_path() {
    if (const char* e = getenv("WWHD_SHADER_CACHE")) return e;
    const char* home = getenv("HOME");
    std::string dir = std::string(home ? home : ".") + "/Library/Caches/BotW";
    mkdir(dir.c_str(), 0755);
    return dir + "/shaders.bin";
}

// registers saved with a shader: everything except ALU constants and unused space
bool cache_saves_reg(uint32_t r) {
    return (r >= 0x2000 && r < 0x4000) || (r >= 0xA000 && r < 0xC000) || (r >= 0xE000 && r < 0x10000);
}

void cache_write_now(uint32_t type, const std::vector<uint8_t>& raw) {
    uLongf csize = compressBound(raw.size());
    std::vector<uint8_t> comp(csize);
    if (compress2(comp.data(), &csize, raw.data(), raw.size(), 6) != Z_OK) return;
    uint32_t hdr[3] = {type, (uint32_t)raw.size(), (uint32_t)csize};
    fwrite(hdr, sizeof hdr, 1, g_cache_out);
    fwrite(comp.data(), 1, csize, g_cache_out);
    fflush(g_cache_out);
}

// Records are compressed and appended on a thread of their own: a record holds the draw's
// registers (~96 KiB raw), and BotW meets new shaders all the time while the world streams in, so
// compressing them on the render thread made frame-time spikes. Pending records are written at exit.
struct CacheWriter {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::pair<uint32_t, std::vector<uint8_t>>> queue;
    bool stop = false;
    std::thread worker;
    void run() {
        host::set_thread_name("shader cache");
        std::unique_lock<std::mutex> lk(m);
        for (;;) {
            cv.wait(lk, [&] { return stop || !queue.empty(); });
            if (queue.empty()) return;
            auto item = std::move(queue.front());
            queue.pop_front();
            lk.unlock();
            cache_write_now(item.first, item.second);
            lk.lock();
        }
    }
    void push(uint32_t type, const std::vector<uint8_t>& raw) {
        {
            std::lock_guard<std::mutex> lk(m);
            if (stop) return;  // shutting down
            if (!worker.joinable()) worker = std::thread([this] { run(); });
            queue.emplace_back(type, raw);
        }
        cv.notify_one();
    }
    ~CacheWriter() {
        {
            std::lock_guard<std::mutex> lk(m);
            stop = true;
        }
        cv.notify_all();
        if (worker.joinable()) worker.join();
    }
};
CacheWriter g_cache_writer;

void cache_write(uint32_t type, const std::vector<uint8_t>& raw) {
    if (!g_cache_out) return;
    g_cache_writer.push(type, raw);
}

template <class T> void put(std::vector<uint8_t>& v, const T& x) {
    const uint8_t* p = (const uint8_t*)&x;
    v.insert(v.end(), p, p + sizeof(T));
}
template <class T> bool get(const uint8_t*& p, const uint8_t* end, T& x) {
    if (p + sizeof(T) > end) return false;
    memcpy(&x, p, sizeof(T));
    p += sizeof(T);
    return true;
}

uint32_t fetch_shader_size(const uint32_t* regs) {
    uint32_t prog = regs[mmSQ_PGM_START_FS] << 8;
    if (!prog) return 0;
    return ld32(prog) == 0x57574653 ? 16 + ld32(prog + 4) * 16 : regs[mmSQ_PGM_START_FS + 1] << 3;
}
}  // namespace

static void cache_record_shader(const uint32_t* regs, bool vertex) {
    if (g_cache_replaying || !g_cache_out) return;
    uint32_t pgm = vertex ? mmSQ_PGM_START_VS : mmSQ_PGM_START_PS;
    uint32_t addr = regs[pgm] << 8, size = regs[pgm + 1] << 3;
    uint32_t fsAddr = vertex ? regs[mmSQ_PGM_START_FS] << 8 : 0, fsSize = vertex ? fetch_shader_size(regs) : 0;
    std::vector<uint8_t> v;
    put(v, (uint32_t)vertex);
    put(v, size);
    put(v, fsSize);
    uint32_t n = 0;
    for (uint32_t r = 0; r < 0x10000; r++)
        if (regs[r] && cache_saves_reg(r)) n++;
    put(v, n);
    v.insert(v.end(), mem::ptr(addr), mem::ptr(addr) + size);
    if (fsSize) v.insert(v.end(), mem::ptr(fsAddr), mem::ptr(fsAddr) + fsSize);
    for (uint32_t r = 0; r < 0x10000; r++)
        if (regs[r] && cache_saves_reg(r)) { put(v, r); put(v, regs[r]); }
    cache_write(kRecShader, v);
}

static void cache_record_pipeline(const uint32_t* regs, Shader* vs, Shader* ps, const LatteFetchShader* fs, uint64_t fsKey,
                                  const TargetFormats& t) {
    if (g_cache_replaying || !g_cache_out) return;
    PipelineRecipe r{};
    r.vsKey = vs->key;
    r.psKey = ps->key;
    r.fsKey = fsKey;
    r.tf = t;
    for (int i = 0; i < 8; i++) r.blend[i] = regs[REGADDR::CB_BLEND0_CONTROL + i];
    r.colorControl = regs[REGADDR::CB_COLOR_CONTROL];
    r.targetMask = regs[REGADDR::CB_TARGET_MASK] & ~g_target_mask_clear;
    uint32_t words[16];
    for (int i = 0; i < 16; i++) words[i] = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + i * 7 + 2];
    recipe_strides(r, words, fs);
    std::vector<uint8_t> v;
    put(v, r);
    if (!g_known_pipelines.insert(hash_bytes(v.data(), v.size())).second) return;
    cache_write(kRecPipeline, v);
}

// load and replay the recipes; runs once on the render thread before the first draw
static void cache_load() {
    std::string path = cache_path();
    if (path == "0") { g_cache_disabled = true; return; }
    double t0 = now_ms();
    g_launch_stats.at_replay = cost_now();
    size_t shaders = 0, pipelines = 0, recipes = 0;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        static std::vector<uint32_t> regs(0x10000);
        std::unordered_map<std::string, uint32_t> copies;
        auto guest_copy = [&](const uint8_t* src, uint32_t size) {
            uint32_t& addr = copies[std::string((const char*)src, size)];
            if (!addr) {
                addr = mem::host_alloc(size, 0x100);
                memcpy(mem::ptr(addr), src, size);
            }
            return addr;
        };
        g_cache_replaying = true;
        g_defer_compiles = true;
        // compaction: the records worth keeping (a shader recipe that made a new shader, a pipeline recipe
        // whose shaders exist), compressed as read
        struct Rec { uint32_t hdr[3]; std::vector<uint8_t> comp; };
        std::vector<Rec> keepShaders;
        std::vector<std::pair<PipelineRecipe, Rec>> keepPipelines;
        size_t records = 0;
        uint32_t hdr[3];
        while (fread(hdr, sizeof hdr, 1, f) == 1) {
            std::vector<uint8_t> comp(hdr[2]), raw(hdr[1]);
            if (fread(comp.data(), 1, hdr[2], f) != hdr[2]) break;
            records++;
            uLongf rsize = hdr[1];
            if (uncompress(raw.data(), &rsize, comp.data(), hdr[2]) != Z_OK || rsize != hdr[1]) break;
            const uint8_t* p = raw.data();
            const uint8_t* end = p + raw.size();
            if (hdr[0] == kRecPipeline) {
                PipelineRecipe r;
                if (get(p, end, r) && g_known_pipelines.insert(hash_bytes(raw.data(), raw.size())).second) {
                    recipes++;
                    keepPipelines.push_back({r, Rec{{hdr[0], hdr[1], hdr[2]}, comp}});
                }
                continue;
            }
            if (hdr[0] != kRecShader) continue;
            uint32_t vertex, size, fsSize, n;
            if (!get(p, end, vertex) || !get(p, end, size) || !get(p, end, fsSize) || !get(p, end, n)) break;
            if (p + size + fsSize + n * 8 > end) break;
            // the microcode goes to guest memory so the normal translation path can read it; one copy per
            // distinct program (records repeat the same few thousand programs under many register states)
            uint32_t prog = guest_copy(p, size);
            p += size;
            uint32_t fsProg = 0;
            if (fsSize) {
                fsProg = guest_copy(p, fsSize);
                p += fsSize;
            }
            std::fill(regs.begin(), regs.end(), 0);
            for (uint32_t i = 0; i < n; i++) {
                uint32_t r, val;
                get(p, end, r);
                get(p, end, val);
                regs[r] = val;
            }
            uint32_t pgm = vertex ? mmSQ_PGM_START_VS : mmSQ_PGM_START_PS;
            regs[pgm] = prog >> 8;
            if (fsSize) regs[mmSQ_PGM_START_FS] = fsProg >> 8;
            uint64_t fsKey = 0;
            LatteFetchShader* fs = vertex ? get_fetch_shader(regs.data(), &fsKey) : nullptr;
            if (vertex && !fs) continue;
            if (vertex) g_fetch.emplace(fetch_wide_key(regs.data()), FetchShaderEntry{fs, fsKey});  // its name in older caches
            const size_t before = g_translations;
            Shader* made = get_shader_uncached(regs.data(), vertex, fs, fsKey);
            // WWHD_REPORT_DUMP=FILE (--shader-cache-report): each shader record's place in the file and its key
            if (g_report_dump && made) fprintf(g_report_dump, "shader %zu %u %016llx %016llx\n", shaders, vertex, (unsigned long long)made->key, (unsigned long long)fsKey);
            if (g_translations > before) keepShaders.push_back(Rec{{hdr[0], hdr[1], hdr[2]}, std::move(comp)});
            shaders++;
        }
        fclose(f);
        g_cache_replaying = false;
        g_defer_compiles = false;
        // Pipeline recipes as their shaders and fetch shader are named now, each pipeline once: a recipe
        // naming an older key (a wide shader key, or a fetch shader by all 16 strides) may name a shader
        // whose own recipe was dropped as a duplicate, and many of them are one pipeline now (BotW:
        // 105,811 recipes written with wide fetch keys). Recipes that don't resolve are queued as they are
        // (a head start may bring their shaders) and dropped when the build finds them unresolved.
        struct Live { PipelineRecipe named; Rec* rec; bool renamed; };
        std::vector<Live> live;
        {
            std::unordered_set<uint64_t> seen;
            for (auto& [r, rec] : keepPipelines) {
                auto vi = g_shaders.find(r.vsKey), pi = g_shaders.find(r.psKey);
                auto fi = g_fetch.find(r.fsKey);
                if (vi == g_shaders.end() || pi == g_shaders.end() || fi == g_fetch.end() || !fi->second.fs) {
                    g_pending_pipelines.push_back(r);
                    continue;
                }
                PipelineRecipe named = r;
                named.vsKey = vi->second->key;
                named.psKey = pi->second->key;
                named.fsKey = fi->second.key;
                recipe_strides(named, r.strides, fi->second.fs);
                named.reserved = 0;
                const uint64_t h = hash_bytes(&named, sizeof named);
                if (!seen.insert(h).second) continue;  // the same pipeline
                g_known_pipelines.insert(h);
                g_pending_pipelines.push_back(named);
                live.push_back({named, &rec, memcmp(&named, &r, sizeof r) != 0});
            }
            pipelines = g_pending_pipelines.size();
        }
        // rewrite the file without the dead weight when it is mostly that: recipes of shaders already made
        // (older keys, or a variant per stale register), pipelines whose shaders no longer resolve or that
        // are one pipeline now. It only ever grew (BotW: 294k shader recipes for 55k shaders, 530 MB).
        // WWHD_NO_CACHE_COMPACT=1: keep it.
        const size_t kept = keepShaders.size() + live.size();
        // (a report compacts only when asked to, WWHD_REPORT_COMPACT=1: for checking the rewrite on a copy)
        if ((!g_cache_report || getenv("WWHD_REPORT_COMPACT")) && !getenv("WWHD_NO_CACHE_COMPACT") && records > 1000 &&
            kept * 10 < records * 7) {
            const std::string tmp = path + ".compact";
            if (FILE* o = fopen(tmp.c_str(), "wb")) {
                bool ok = true;
                for (auto& rec : keepShaders)
                    ok = ok && fwrite(rec.hdr, sizeof rec.hdr, 1, o) == 1 && fwrite(rec.comp.data(), 1, rec.comp.size(), o) == rec.comp.size();
                for (auto& l : live) {
                    Rec& rec = *l.rec;
                    if (l.renamed) {
                        uLongf csize = compressBound(sizeof l.named);
                        rec.comp.resize(csize);
                        if (compress2(rec.comp.data(), &csize, (const Bytef*)&l.named, sizeof l.named, 6) != Z_OK) continue;
                        rec.comp.resize(csize);
                        rec.hdr[1] = sizeof l.named;
                        rec.hdr[2] = (uint32_t)csize;
                    }
                    ok = ok && fwrite(rec.hdr, sizeof rec.hdr, 1, o) == 1 && fwrite(rec.comp.data(), 1, rec.comp.size(), o) == rec.comp.size();
                }
                ok = fclose(o) == 0 && ok;
                if (ok && rename(tmp.c_str(), path.c_str()) == 0)
                    LOG("[gfx] shader cache compacted: %zu of %zu records kept (%zu shaders, %zu pipelines)", kept, records,
                        keepShaders.size(), live.size());
                else
                    remove(tmp.c_str());
            }
        }
    }
    void headstart_load();  // shader_headstart.mm
    headstart_load();
    if (!g_cache_report) {
        warm_deferred_in_background(g_deferred_shaders);
        g_cache_out = fopen(path.c_str(), "ab");
    }
    g_launch_stats.replay_ms = now_ms() - t0;
    if (shaders || pipelines) {
        size_t srcBytes = 0, programs = 0;
        std::unordered_set<uint64_t> bases;
        std::unordered_set<const Shader*> seen;  // g_shaders also maps wide keys to the shaders they share
        for (auto& [k, sh] : g_shaders)
            if (sh && sh->dec && sh->dec->strBuf_shaderSource && seen.insert(sh).second) srcBytes += sh->dec->strBuf_shaderSource->getLen();
        LOG("[gfx] shader cache: replayed %zu shaders (%zu translations), %zu pipelines queued (%zu recipes read, %zu fetch programs; %.0f ms) from %s; %.0f MiB of shader source held",
            shaders, g_translations, pipelines, recipes, g_fetch_programs.size(), now_ms() - t0, path.c_str(), srcBytes / 1048576.0);
        (void)programs;
        (void)bases;
    }
}

// build queued pipelines whose shaders have finished compiling, at most `budget` of them and only
// while fewer than `maxInFlight` compiles are running; recipes that can't be resolved are dropped
static size_t g_recipes_built, g_recipes_dropped;
// wall-clock time (now_ms) after which the background warm-up stops for this frame; 0 = no limit
static double g_warm_deadline_ms = 0;
static void build_pending_pipelines(int budget, int maxInFlight) {
    if (g_pending_pipelines.empty()) return;
    static std::vector<uint32_t> regs(0x10000);
    g_cache_replaying = true;
    g_building_ahead = true;
    // a recipe's write mask is the one its pipeline was built with: the latest draw's merged-pass mask
    // (left set between frames) must not clear more of it, or the build makes a pipeline no draw asks for
    const uint32_t drawMaskClear = g_target_mask_clear;
    g_target_mask_clear = 0;
    // the queue holds ~10^5 recipes at startup; per-frame calls check a window of it and resume from a
    // cursor next frame instead of rescanning everything (`--warm-shaders` passes INT_MAX: full scan)
    static size_t cursor = 0;
    size_t scan = budget == INT_MAX ? SIZE_MAX : 2048;
    size_t i = scan != SIZE_MAX && cursor < g_pending_pipelines.size() ? cursor : 0;
    for (; i < g_pending_pipelines.size() && scan > 0 && budget > 0 && g_compiles_in_flight < maxInFlight; scan--) {
        if (g_warm_deadline_ms && (scan & 15) == 0 && now_ms() > g_warm_deadline_ms) break;
        PipelineRecipe& r = g_pending_pipelines[i];
        auto vi = g_shaders.find(r.vsKey), pi = g_shaders.find(r.psKey);
        auto fi = g_fetch.find(r.fsKey);
        auto finallyFailed = [](Shader* sh) { return sh->state == CS_FAILED && (!sh->dec || sh->attempts >= kCompileAttempts); };
        if (vi == g_shaders.end() || pi == g_shaders.end() || fi == g_fetch.end() || !fi->second.fs ||
            finallyFailed(vi->second) || finallyFailed(pi->second)) {
            g_pending_pipelines[i] = g_pending_pipelines.back();  // unusable recipe
            g_pending_pipelines.pop_back();
            g_recipes_dropped++;
            continue;
        }
        retry_failed_compile(vi->second);
        retry_failed_compile(pi->second);
        if (vi->second->state != CS_READY || pi->second->state != CS_READY) { i++; continue; }
        for (int k = 0; k < 8; k++) regs[REGADDR::CB_BLEND0_CONTROL + k] = r.blend[k];
        regs[REGADDR::CB_COLOR_CONTROL] = r.colorControl;
        regs[REGADDR::CB_TARGET_MASK] = r.targetMask;
        for (int k = 0; k < 16; k++) regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + k * 7 + 2] = r.strides[k];
        get_pipeline(regs.data(), vi->second, pi->second, fi->second.fs, fi->second.key, r.tf);
        g_pending_pipelines[i] = g_pending_pipelines.back();
        g_pending_pipelines.pop_back();
        g_recipes_built++;
        budget--;
    }
    cursor = i;
    g_target_mask_clear = drawMaskClear;
    g_building_ahead = false;
    g_cache_replaying = false;
}

// build cached pipelines whose shaders have finished compiling, within a time budget per frame that
// follows how much slack the game's frames have: a handful of milliseconds in menus and when standing
// still (frames well under 33 ms), almost nothing when the game is busy. A fixed 16 + 16 per frame left
// ~60,000 recorded pipelines unbuilt for minutes, so the game built hundreds of them on demand in a
// single frame (47 of 62 logged hitches). WWHD_WARM_MS scales the budget; 0 = the old fixed counts.
void cache_warm_step() {
    // background compiles keep the startup burst from starving the game, and none start while the game's
    // own compiles keep the compiler busy (WWHD_BG_COMPILES, default 24 in flight)
    static const int maxInFlight = getenv("WWHD_BG_COMPILES") ? atoi(getenv("WWHD_BG_COMPILES")) : 24;
    static const double warmScale = getenv("WWHD_WARM_MS") ? atof(getenv("WWHD_WARM_MS")) : 1.0;
    static double lastCall = now_ms();
    const double t0 = now_ms();
    const double frameMs = t0 - lastCall;  // the previous frame's wall time
    lastCall = t0;
    const double budgetMs = warmScale * (frameMs < 20 ? 8.0 : frameMs < 28 ? 3.0 : 0.5);
    g_warm_deadline_ms = warmScale > 0 ? t0 + budgetMs : 0;
    const int perFrame = warmScale > 0 ? 100000 : 16;
    for (int n = 0; n < perFrame && !g_deferred_shaders.empty() && g_compiles_in_flight < maxInFlight;) {
        if (g_warm_deadline_ms && now_ms() > g_warm_deadline_ms) break;
        Shader* s = g_deferred_shaders.back();
        g_deferred_shaders.pop_back();
        if (s->state.load() == CS_DEFERRED) { compile_deferred(s); n++; }
    }
    static bool queued = false;
    if (!g_pending_pipelines.empty()) queued = true;
    build_pending_pipelines(perFrame, maxInFlight);
    g_warm_deadline_ms = 0;
    if (queued && g_pending_pipelines.empty()) {
        queued = false;
        LOG("[gfx] background pipelines done by frame %llu: %zu built, %zu unresolved", (unsigned long long)R.frame,
            g_recipes_built, g_recipes_dropped);
        if (g_launch_stats.at_replay.wall_ms > 0)
            LOG("[gfx] launch: cached shaders and pipelines ready %.1f s after the process started (%.1f s to the first draw, replay "
                "%.1f s, pipeline build %.1f s; %zu pipelines); since the replay began: %s",
                (now_ms() - g_process_start_ms) / 1000.0, (g_launch_stats.at_replay.wall_ms - g_process_start_ms) / 1000.0,
                g_launch_stats.replay_ms / 1000.0,
                (now_ms() - g_launch_stats.at_replay.wall_ms - g_launch_stats.replay_ms) / 1000.0, g_pipelines.size(),
                cost_since(g_launch_stats.at_replay).c_str());
    }
    if (g_launch_stats.windows < 2 && g_launch_stats.at_replay.wall_ms > 0 &&
        now_ms() - g_launch_stats.at_replay.wall_ms >= 60000.0 * (g_launch_stats.windows + 1)) {
        g_launch_stats.windows++;
        LOG("[gfx] launch: first %d s after the shader cache replay began (frame %llu): %s; %zu pipelines built, %zu recipes queued, "
            "%zu bound by draws",
            60 * g_launch_stats.windows, (unsigned long long)R.frame, cost_since(g_launch_stats.at_replay).c_str(), g_pipelines.size(),
            g_pending_pipelines.size(), g_pipelines_bound);
    }
}

enum Skip { SK_GS, SK_RASTER_KILL, SK_NO_FETCH, SK_NO_SHADER, SK_NO_TARGET, SK_PRIM, SK_PASS, SK_PIPELINE, SK_CULL, SK_SCISSOR, SK_COMPILING,
            SK_DROPPED_DEPTH, SK_DROPPED_COLOR, SK_PIPE_COMPILING, SK_COUNT };
static uint64_t g_skip[SK_COUNT];
uint64_t g_alpha_to_mask_draws = 0;
// ---------------------------------------------------------------- occlusion queries
// Every draw pass carries a visibility result buffer; while a query is open each pass counts the
// samples that pass depth/stencil into its own 8-byte slot (a query can span passes). When the
// command buffer holding the query's last pass completes, the slots are summed and reported
// (wwhd_query_result), scaled back to the game's resolution (the samples the guest GPU would count).
namespace {
constexpr uint32_t kOcclSlots = 4096;  // ring; a slot is reused only frames after its result was read
id<MTLBuffer> g_occl_buf = nil;
uint32_t g_occl_next = 0;
bool g_occl_open = false;
uint32_t g_occl_addr = 0;
std::vector<uint32_t> g_occl_slots;  // the open query's slots
int64_t g_occl_enc_slot = -1;        // slot counting on the open pass (-1: none)
uint64_t g_occl_skips_at_begin = 0;
float g_occl_area = 1.0f;            // target texels per guest pixel of the query's draws (internal resolution)
uint64_t g_occl_enc = 0;             // the pass (g_enc_serial) counting into g_occl_enc_slot
uint64_t occl_lost_draws() {  // draws that should have counted samples but did not run
    return g_skip[SK_COMPILING] + g_skip[SK_PIPE_COMPILING] + g_skip[SK_NO_SHADER] + g_skip[SK_PASS] + g_skip[SK_NO_TARGET] +
           g_skip[SK_GS];
}
void occl_count_on_current() {
    if (!enc_pass_open() || !g_occl_buf) return;
    uint32_t slot = g_occl_next++ % kOcclSlots;
    ((uint64_t*)g_occl_buf.contents)[slot] = 0;
    q_visibility(MTLVisibilityResultModeCounting, slot * 8);
    g_occl_enc_slot = slot;
    g_occl_enc = g_enc_serial;
    g_occl_slots.push_back(slot);
}
}  // namespace
static void occl_attach(MTLRenderPassDescriptor* rp) {
    if (!g_occl_buf) {
        g_occl_buf = [R.device newBufferWithLength:kOcclSlots * 8 options:MTLResourceStorageModeShared];
        g_occl_buf.label = @"occlusion query results";
    }
    rp.visibilityResultBuffer = g_occl_buf;
}
static void occl_new_encoder() {
    g_occl_enc_slot = -1;
    g_occl_enc = 0;
    if (g_occl_open) occl_count_on_current();
}
void query_begin(uint32_t addr) {
    if (g_occl_open && g_occl_enc == g_enc_serial && enc_pass_open() && g_occl_enc_slot >= 0)  // unbalanced: drop the open one
        q_visibility(MTLVisibilityResultModeDisabled, 0);
    g_occl_open = true;
    g_occl_addr = addr;
    g_occl_slots.clear();
    g_occl_skips_at_begin = occl_lost_draws();
    g_occl_area = 1.0f;
    g_occl_enc_slot = -1;
    g_occl_enc = 0;
    // the current pass may predate the buffer (it is attached to every pass, so only the first)
    if (enc_pass_open()) occl_count_on_current();
}
void query_end(uint32_t addr, uint32_t gen) {
    if (!g_occl_open || addr != g_occl_addr) {
        render::wwhd_query_result(addr, gen, 0, false);
        return;
    }
    if (enc_pass_open() && g_occl_enc == g_enc_serial && g_occl_enc_slot >= 0)
        q_visibility(MTLVisibilityResultModeDisabled, 0);
    g_occl_open = false;
    g_occl_enc_slot = -1;
    g_occl_enc = 0;
    const bool ok = occl_lost_draws() == g_occl_skips_at_begin;
    const float sc = g_occl_area;
    std::vector<uint32_t> slots;
    slots.swap(g_occl_slots);
    id<MTLBuffer> buf = g_occl_buf;
    q_command_buffer(^(id<MTLCommandBuffer> cmd) { [cmd addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        uint64_t sum = 0;
        if (buf)
            for (uint32_t s : slots) sum += ((const uint64_t*)buf.contents)[s];
        if (sc > 0.0f && sc != 1.0f) sum = (uint64_t)((double)sum / sc + 0.5);
        render::wwhd_query_result(addr, gen, sum, ok && cb.status == MTLCommandBufferStatusCompleted);
    }]; });
}
  // draws with DB_ALPHA_TO_MASK enabled (render thread)
static const char* kSkipNames[SK_COUNT] = {"geometry-shader", "raster-kill", "no-fetch-shader", "shader-failed", "no-target",
                                           "unsupported-prim", "no-pass", "pipeline-failed", "cull-all", "empty-scissor",
                                           "compiling", "dropped-depth", "dropped-color", "pipeline-compiling"};
void report_skips() {
    char buf[512];
    int n = 0;
    for (int i = 0; i < SK_COUNT; i++)
        if (g_skip[i]) n += snprintf(buf + n, sizeof buf - n, " %s=%llu", kSkipNames[i], (unsigned long long)g_skip[i]);
    if (n) LOG("[gfx] skipped draws:%s", buf);
    if (g_streamout_draws) LOG("[gfx] stream-out draws so far: %llu (%llu without a render target)", (unsigned long long)g_streamout_draws, (unsigned long long)g_streamout_notarget);
    LOG("[gfx] %zu shaders (%zu names), %zu pipelines (%zu bound by draws this session); ms decompile %.0f, msl %.0f, pipeline %.0f",
        g_translations, g_shaders.size(), g_pipelines.size(), g_pipelines_bound, g_t_decompile, g_t_msl, g_t_pipeline);
    if (g_key_checks)
        LOG("[gfx shader key] %llu wide keys verified, %llu violations", (unsigned long long)g_key_checks,
            (unsigned long long)g_key_violations);
    if (g_must_run_waits)
        LOG("[gfx] draws that waited for their compile (targets not redrawn every frame): %llu, %.0f ms in all",
            (unsigned long long)g_must_run_waits, g_must_run_wait_ms);
    extern uint64_t g_stat_full_checks, g_stat_uploads, g_stat_invalidates, g_stat_invalidated_surfaces;
    extern uint64_t g_stat_hashed_bytes;
    uint64_t faults, protectedPages;
    wwatch::take_stats(faults, protectedPages);
    extern double g_stat_hash_ms, g_stat_decode_ms;
    extern uint64_t g_stat_pass_splits;
    LOG("[gfx] last 300 frames: texture hash %.0f ms, decode+upload %.0f ms, render passes split by uploads %llu",
        g_stat_hash_ms, g_stat_decode_ms, (unsigned long long)g_stat_pass_splits);
    g_stat_hash_ms = g_stat_decode_ms = 0;
    g_stat_pass_splits = 0;
    extern uint64_t g_stat_unarmed_checks, g_stat_became_dynamic, g_stat_partial_checks;
    LOG("[gfx] last 300 frames: %llu full texture checks (%.1f MiB hashed; %llu checks hashed only the chunks written), %llu uploads, "
        "%llu invalidates marking %llu surfaces, %llu texture page write faults, %llu pages protected, %llu checks left textures unarmed "
        "(%llu became dynamic)",
        (unsigned long long)g_stat_full_checks, g_stat_hashed_bytes / 1048576.0, (unsigned long long)g_stat_partial_checks,
        (unsigned long long)g_stat_uploads, (unsigned long long)g_stat_invalidates, (unsigned long long)g_stat_invalidated_surfaces,
        (unsigned long long)faults, (unsigned long long)protectedPages, (unsigned long long)g_stat_unarmed_checks,
        (unsigned long long)g_stat_became_dynamic);
    g_stat_full_checks = g_stat_uploads = g_stat_invalidates = g_stat_invalidated_surfaces = g_stat_hashed_bytes = 0;
    g_stat_unarmed_checks = g_stat_became_dynamic = g_stat_partial_checks = 0;
}

bool probe_draw_eligible(Surface* const* colors, const Surface* depth, Surface* const* sampled, int nSampled);
void probe_draw_done(Surface* s);
// WWHD_ALIAS_CENSUS=1: draws whose targets were first brought up to date from another surface at the same guest address
// (metal_surfaces.mm update_from_dynamic), by whether the draw could replace all of the target anyway: a single quad
// with the whole target in its viewport and scissor, every channel written, no blending and no depth buffer. Such a
// copy is wasted if the quad does cover the target; this counts candidates, it proves nothing.
struct AliasRow { uint64_t draws = 0, copies = 0, bytes = 0; uint32_t w = 0, h = 0, format = 0; bool full = false; };
static std::map<std::tuple<uint32_t, uint32_t, uint32_t>, AliasRow> g_alias_rows;  // target, its size, pixel shader
static void alias_census_draw(const uint32_t* regs, uint32_t prim, uint32_t count, Surface* const* colors, Surface* depth, const RasterState& rs,
                              uint32_t w, uint32_t h, uint64_t copies, uint64_t bytes) {
    Surface* t = depth;
    bool channels = true;
    for (int i = 7; i >= 0; i--)
        if (colors[i]) {
            t = colors[i];
            channels = channels && ((regs[REGADDR::CB_TARGET_MASK] >> (i * 4)) & 0xF) == 0xF;
        }
    if (!t) return;
    const bool blend = (regs[REGADDR::CB_COLOR_CONTROL] >> 8) & 0xFF;
    const double x0 = std::min(rs.vp.originX, rs.vp.originX + rs.vp.width), x1 = std::max(rs.vp.originX, rs.vp.originX + rs.vp.width);
    const double y0 = std::min(rs.vp.originY, rs.vp.originY + rs.vp.height), y1 = std::max(rs.vp.originY, rs.vp.originY + rs.vp.height);
    const bool covers = x0 < 1 && y0 < 1 && x1 > w - 1.0 && y1 > h - 1.0 && !rs.scissor.x && !rs.scissor.y && rs.scissor.width == w &&
                        rs.scissor.height == h;
    AliasRow& r = g_alias_rows[{t->addr, t->width << 16 | t->height, regs[mmSQ_PGM_START_PS] << 8}];
    r.full = (prim == 0x11 || prim == 0x13 || prim == 4 || prim == 5 || prim == 6) && count <= 6 && covers && channels && !blend && !depth;
    r.draws++;
    r.copies += copies;
    r.bytes += bytes;
    r.w = t->width, r.h = t->height, r.format = t->format;
}
void alias_census_report() {
    if (g_alias_rows.empty()) return;
    uint64_t copies = 0, bytes = 0, fullCopies = 0, fullBytes = 0;
    std::vector<std::pair<uint64_t, std::string>> rows;
    for (auto& [k, r] : g_alias_rows) {
        copies += r.copies, bytes += r.bytes;
        if (r.full) fullCopies += r.copies, fullBytes += r.bytes;
        char t[160];
        snprintf(t, sizeof t, "%08X %ux%u f%X PS %08X: %.2f copies/frame, %.2f MiB/frame, %s", std::get<0>(k), r.w, r.h, r.format, std::get<2>(k),
                 r.copies / 300.0, r.bytes / 300.0 / 1048576.0, r.full ? "could cover the target" : "partial, blended or with depth");
        rows.push_back({r.bytes, t});
    }
    LOG("[alias-census] last 300 frames: %.1f copies/frame into targets (%.1f MiB/frame), %.1f (%.1f MiB) before a draw that could cover the "
        "target", copies / 300.0, bytes / 300.0 / 1048576.0, fullCopies / 300.0, fullBytes / 300.0 / 1048576.0);
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = 0; i < rows.size() && i < 16; i++) LOG("[alias-census]   %s", rows[i].second.c_str());
    g_alias_rows.clear();
}

void draw(const uint32_t* regs, uint32_t prim, uint32_t count, uint32_t indexType, uint32_t indexAddr, uint32_t baseVertex,
          uint32_t instances) {
    g_log_uniforms = false;
    enc_set_direct(capturing() || pass_timing_on());  // captures and pass timing read and time the encoder in place
    static bool cacheLoaded = (cache_load(), true);
    (void)cacheLoaded;
    R.drawCount++;
    extern uint32_t g_draws_since_commit;
    g_draws_since_commit++;
    DLOG("[draw] prim %X count %u idx %u@%08X VS %08X PS %08X CB0 %08X info %08X DB %08X depthctl %08X blend %08X mask %08X clip %08X cull %08X",
         prim, count, indexType, indexAddr, regs[mmSQ_PGM_START_VS] << 8, regs[mmSQ_PGM_START_PS] << 8, regs[mmCB_COLOR0_BASE],
         regs[mmCB_COLOR0_INFO], regs[mmDB_DEPTH_BASE], regs[REGADDR::DB_DEPTH_CONTROL], regs[REGADDR::CB_COLOR_CONTROL],
         regs[REGADDR::CB_TARGET_MASK], regs[REGADDR::PA_CL_CLIP_CNTL], regs[REGADDR::PA_SU_SC_MODE_CNTL]);
    for (int i = 1; i < 8; i++)  // the other colour targets the mask writes
        if ((regs[REGADDR::CB_TARGET_MASK] >> (i * 4)) & 0xF)
            DLOG("[draw]   CB%d %08X info %08X", i, regs[mmCB_COLOR0_BASE + i], regs[mmCB_COLOR0_INFO + i]);
    if (!count || !instances) return;
    ((uint32_t*)regs)[REGADDR::VGT_PRIMITIVE_TYPE] = prim;
    if (regs[REGADDR::VGT_GS_MODE] & 3) { g_skip[SK_GS]++; return; }  // geometry shaders: not supported yet
    const bool streamout = regs[mmVGT_STRMOUT_EN] != 0;
    // rasterization disabled: only a stream-out pass (vertex shader writing a buffer) has an effect
    if ((regs[REGADDR::PA_CL_CLIP_CNTL] & (1 << 22)) && !streamout) { g_skip[SK_RASTER_KILL]++; return; }

    uint64_t fsKey = 0;
    LatteFetchShader* fs = get_fetch_shader(regs, &fsKey);
    if (!fs) {
        if (g_skip[SK_NO_FETCH]++ < 5) {
            uint32_t prog = regs[mmSQ_PGM_START_FS] << 8;
            LOG("[gfx] no fetch shader: FS=%08X size=%X words %08X %08X %08X %08X", prog, regs[mmSQ_PGM_START_FS + 1] << 3,
                prog ? ld32(prog) : 0, prog ? ld32(prog + 4) : 0, prog ? ld32(prog + 8) : 0, prog ? ld32(prog + 12) : 0);
        }
        return;
    }
    if (regs[mmDB_ALPHA_TO_MASK] & 1) g_alpha_to_mask_draws++;  // alpha-to-coverage: not implemented (report)
    Shader* vs = get_shader(regs, true, fs, fsKey);
    Shader* ps = get_shader(regs, false, fs, fsKey);
    if (!vs || !ps) { g_skip[SK_NO_SHADER]++; return; }
    if (vs->tstate.load(std::memory_order_acquire) != CS_READY || ps->tstate.load(std::memory_order_acquire) != CS_READY) {
        // still translating on a worker: wait within the compile budget, or skip the draw this frame. The
        // pixel shader's outputs aren't known yet, so any bound target not redrawn every frame counts
        // (those draws wait until done, as for compiles)
        bool must = false;
        // colour: outputs the shader exports (CB_SHADER_MASK) that the target mask lets through
        const uint32_t written = regs[REGADDR::CB_TARGET_MASK] & regs[mmCB_SHADER_MASK];
        for (int i = 0; i < 8 && !must; i++)
            if (((written >> (4 * i)) & 0xF) && regs[mmCB_COLOR0_BASE + i]) must = color_must_run(regs, i);
        if (!must && LatteMRT::GetActiveDepthBufferMask(*(const LatteContextRegister*)regs) && regs[mmDB_DEPTH_BASE])
            must = depth_must_run(regs);
        g_draw_must_run = must;
        const bool ready = wait_compiled(vs->tstate) && wait_compiled(ps->tstate);
        g_draw_must_run = false;
        if (!ready) { g_skip[vs->tstate == CS_FAILED || ps->tstate == CS_FAILED ? SK_NO_SHADER : SK_COMPILING]++; return; }
    }
    if (!vs->dec || !ps->dec) { g_skip[SK_NO_SHADER]++; return; }  // translation failed
    // must this draw run even if its compile takes longer than the budget? (see wait_compiled)
    const LatteContextRegister& lcr = *(const LatteContextRegister*)regs;
    uint8_t mask = LatteMRT::GetActiveColorBufferMask(ps->dec, lcr);
    {
        bool must = false;
        for (int i = 0; i < 8 && !must; i++)
            if ((mask & (1 << i)) && regs[mmCB_COLOR0_BASE + i]) must = color_must_run(regs, i);
        if (!must && LatteMRT::GetActiveDepthBufferMask(lcr) && regs[mmDB_DEPTH_BASE]) must = depth_must_run(regs);
        g_draw_must_run = must;
    }
    struct MustRunReset { ~MustRunReset() { g_draw_must_run = false; } } mustRunReset;
    retry_failed_compile(vs, g_draw_must_run);
    retry_failed_compile(ps, g_draw_must_run);
    if (vs->state == CS_FAILED || ps->state == CS_FAILED) { g_skip[SK_NO_SHADER]++; return; }
    compile_deferred(vs);
    compile_deferred(ps);
    if (!wait_compiled(vs->state) || !wait_compiled(ps->state)) {
        g_skip[SK_COMPILING]++;
        return;
    }
    rprof::mark(rprof::kShader);

    // Textures first, then the render targets (Cemu: LatteTexture_updateTextures, then UpdateCurrentFBO).
    // A lookup that created or dropped surfaces (a texture grown to more mips or slices, an absorbed one)
    // can leave earlier lookups of this draw stale: everything is looked up again.
    static Surface* sampled[64];
    int nSampled = 0;
    const uint64_t syncCopies = g_target_sync_copies, syncBytes = g_target_sync_bytes;
    TexView* colorViews[8] = {};
    TexView* depthView = nullptr;
    const bool wantDepth = LatteMRT::GetActiveDepthBufferMask(lcr);
    for (int attempt = 0; attempt < 4; attempt++) {
        g_repeat_texture_init = false;
        nSampled = 0;
        memset(g_unit_tex_valid, 0, sizeof g_unit_tex_valid);
        for (Shader* sh : {vs, ps}) {
            const int st = sh == vs ? 0 : 1;
            uint32_t texBase = sh == vs ? REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS : REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS;
            for (int u = 0; u < sh->dec->textureUnitListCount; u++) {
                uint8_t unit = sh->dec->textureUnitList[u];
                TexView* v = sampled_texture(&regs[texBase + unit * 7], sh->dec->textureUsesDepthCompare[unit]);
                if (unit < 18) { g_unit_tex[st][unit] = v; g_unit_tex_valid[st][unit] = true; }
                if (v && nSampled < 64) sampled[nSampled++] = v->tex;
            }
        }
        for (int i = 0; i < 8; i++) colorViews[i] = (mask & (1 << i)) ? color_target(regs, i) : nullptr;
        depthView = wantDepth ? depth_target(regs) : nullptr;
        if (!g_repeat_texture_init) break;
    }
    rprof::mark(rprof::kTextures);

    Surface* colors[8] = {};
    uint32_t colorSlices[8] = {}, colorMips[8] = {}, depthSlice = 0, depthMip = 0;
    for (int i = 0; i < 8; i++)
        if (colorViews[i]) { colors[i] = colorViews[i]->tex; colorSlices[i] = colorViews[i]->firstSlice; colorMips[i] = colorViews[i]->firstMip; }
    Surface* depth = depthView ? depthView->tex : nullptr;
    if (depthView) { depthSlice = depthView->firstSlice; depthMip = depthView->firstMip; }
    if (depth && depth->width == 1280 && depth->height == 720) R.mainDepthAddr = depth->addr;
    // terrain build passes: draws into array targets, logged once per program and target (how the game
    // builds its terrain and grass layers when an area loads; WWHD_NO_ARRAY_LOG=1 turns it off)
    static const bool arrayLog = getenv("WWHD_NO_ARRAY_LOG") == nullptr;
    if (arrayLog)
        for (int i = 0; i < 8; i++) {
            // array targets and every other data target (not screen-shaped: grass, terrain, interaction maps)
            if (!colors[i]) continue;
            {
                const uint32_t cw = colors[i]->width >> colorMips[i], ch = colors[i]->height >> colorMips[i];
                const float r = ch ? (float)cw * 9.0f / ((float)ch * 16.0f) : 0.0f;
                if (colors[i]->slices <= 1 && cw >= 160 && r > 0.97f && r < 1.03f) continue;
            }
            static std::set<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>> seen;
            static int logged = 0;
            TexView* src0 = ps->dec->textureUnitListCount ? g_unit_tex[1][ps->dec->textureUnitList[0]] : nullptr;
            const uint32_t srcKey = src0 ? src0->tex->addr ^ (src0->tex->width << 20) ^ src0->tex->format : 0;
            if (logged >= 2500 || !seen.insert({regs[mmSQ_PGM_START_PS] << 8, colors[i]->addr, colorMips[i], srcKey}).second) break;
            logged++;
            std::string l;
            char t[200];
            snprintf(t, sizeof t, "[arraydraw] f%llu VS %08X PS %08X prim %u count %u blend %08X/%08X mask %08X", (unsigned long long)R.frame,
                     regs[mmSQ_PGM_START_VS] << 8, regs[mmSQ_PGM_START_PS] << 8, prim, count, regs[REGADDR::CB_COLOR_CONTROL],
                     regs[REGADDR::CB_BLEND0_CONTROL], regs[REGADDR::CB_TARGET_MASK]);
            l = t;
            snprintf(t, sizeof t, " vp %.2f,%.2f %.2fx%.2f", gx2::bitsf(regs[REGADDR::PA_CL_VPORT_XOFFSET]) - gx2::bitsf(regs[REGADDR::PA_CL_VPORT_XSCALE]),
                     gx2::bitsf(regs[REGADDR::PA_CL_VPORT_YOFFSET]) - gx2::bitsf(regs[REGADDR::PA_CL_VPORT_YSCALE]),
                     2 * gx2::bitsf(regs[REGADDR::PA_CL_VPORT_XSCALE]), 2 * gx2::bitsf(regs[REGADDR::PA_CL_VPORT_YSCALE]));
            l += t;
            {  // the first four vertices (two floats each) and the target/shader masks
                const uint32_t vb = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START];
                const uint32_t stride = (regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + 2] >> 11) & 0xFFFF;
                snprintf(t, sizeof t, " smask %08X v %.3f,%.3f %.3f,%.3f %.3f,%.3f %.3f,%.3f", regs[mmCB_SHADER_MASK], bitsf_(ld32(vb)),
                         bitsf_(ld32(vb + 4)), bitsf_(ld32(vb + stride)), bitsf_(ld32(vb + stride + 4)), bitsf_(ld32(vb + 2 * stride)),
                         bitsf_(ld32(vb + 2 * stride + 4)), bitsf_(ld32(vb + 3 * stride)), bitsf_(ld32(vb + 3 * stride + 4)));
                l += t;
            }
            for (int k = 0; k < 8; k++)
                if (colors[k]) {
                    snprintf(t, sizeof t, " | CB%d %08X %ux%u x%u f%X slice %u mip %u", k, colors[k]->addr, colors[k]->width, colors[k]->height,
                             colors[k]->slices, colors[k]->format, colorSlices[k], colorMips[k]);
                    l += t;
                }
            for (int st = 0; st < 2; st++) {
                Shader* sh = st ? ps : vs;
                const uint32_t samplerBase = st ? SAMPLER_BASE_INDEX_PIXEL : SAMPLER_BASE_INDEX_VERTEX;
                for (int u = 0; u < sh->dec->textureUnitListCount; u++) {
                    const uint8_t unit = sh->dec->textureUnitList[u];
                    TexView* v = unit < 18 ? g_unit_tex[st][unit] : nullptr;
                    if (!v) continue;
                    const uint32_t si = sh->dec->textureUnitSamplerAssignment[unit] + samplerBase;
                    snprintf(t, sizeof t, " | %s t%u %08X %ux%u x%u f%X gpu%d mips %u+%u sl %u+%u smp %08X %08X", st ? "PS" : "VS", unit, v->tex->addr,
                             v->tex->width, v->tex->height, v->tex->slices, v->tex->format, v->tex->gpuWritten, v->firstMip, v->numMip, v->firstSlice,
                             v->numSlice, regs[REGADDR::SQ_TEX_SAMPLER_WORD0_0 + si * 3], regs[REGADDR::SQ_TEX_SAMPLER_WORD0_0 + si * 3 + 1]);
                    l += t;
                }
            }
            LOG("%s", l.c_str());
            g_log_uniforms = true;
            // the programs' MSL, once each (build/arraydraw_ps_<addr>.metal), translated again when released
            for (int stage = 0; stage < 2; stage++) {
                static std::set<uint32_t> written;
                const bool vert = stage == 0;
                const uint32_t reg = vert ? mmSQ_PGM_START_VS : mmSQ_PGM_START_PS;
                const uint32_t addr = regs[reg] << 8, size = regs[reg + 1] << 3;
                if (!written.insert(addr).second) continue;
                Shader* sh = vert ? vs : ps;
                std::string src;
                if (sh->dec && sh->dec->strBuf_shaderSource) src = sh->dec->strBuf_shaderSource->c_str();
                else {
                    Shader probe;
                    const bool wasDefer = g_defer_compiles;
                    g_defer_compiles = true;
                    translate_shader(&probe, regs, vert, vert ? fs : nullptr, program_hash(addr, size) ^ 0x4444, addr, size, false);
                    g_defer_compiles = wasDefer;
                    if (!g_deferred_shaders.empty() && g_deferred_shaders.back() == &probe) g_deferred_shaders.pop_back();
                    if (probe.dec && probe.dec->strBuf_shaderSource) src = probe.dec->strBuf_shaderSource->c_str();
                }
                char name[96];
                snprintf(name, sizeof name, "build/arraydraw_%s_%08X.metal", vert ? "vs" : "ps", addr);
                if (FILE* f = fopen(name, "w")) { fputs(src.c_str(), f); fclose(f); }
            }
            break;
        }
    // Metal requires matching attachment sizes; drop mismatching ones. Sizes here are the textures'
    // (internal resolution) at the attached level; kx/ky = texture pixels per guest pixel of the target.
    auto levelW = [](Surface* t, uint32_t mip) { return (uint32_t)std::max<NSUInteger>(t->tex.width >> mip, 1); };
    auto levelH = [](Surface* t, uint32_t mip) { return (uint32_t)std::max<NSUInteger>(t->tex.height >> mip, 1); };
    uint32_t w = 0, h = 0;
    float kx = 1.0f, ky = 1.0f;
    for (int i = 0; i < 8; i++)
        if (colors[i]) { w = levelW(colors[i], colorMips[i]); h = levelH(colors[i], colorMips[i]); kx = colors[i]->sx; ky = colors[i]->sy; break; }
    if (depth && w && (levelW(depth, depthMip) < w || levelH(depth, depthMip) < h))
        for (auto* c : colors)
            if (c) { depth = match_depth_scale(depth, c); break; }
    if (depth && w && (levelW(depth, depthMip) < w || levelH(depth, depthMip) < h)) { depth = nullptr; g_skip[SK_DROPPED_DEPTH]++; }
    if (!w && depth) { w = levelW(depth, depthMip); h = levelH(depth, depthMip); kx = depth->sx; ky = depth->sy; }
    for (int i = 0; i < 8; i++)
        if (colors[i] && (levelW(colors[i], colorMips[i]) != w || levelH(colors[i], colorMips[i]) != h)) {
            DLOG("[draw]   CB%d %08X dropped: %ux%u, the pass is %ux%u", i, colors[i]->addr, levelW(colors[i], colorMips[i]),
                 levelH(colors[i], colorMips[i]), w, h);
            colors[i] = nullptr;
            g_skip[SK_DROPPED_COLOR]++;
        }
    for (int i = 1; i < 8; i++)
        if (colors[i])
            DLOG("[draw]   -> CB%d %08X %ux%u (texture %lux%lu, mip %u slice %u)", i, colors[i]->addr, colors[i]->width, colors[i]->height,
                 (unsigned long)colors[i]->tex.width, (unsigned long)colors[i]->tex.height, colorMips[i], colorSlices[i]);
    const bool noAttachments = !w && streamout && (regs[REGADDR::PA_CL_CLIP_CNTL] & (1 << 22));
    if (noAttachments) { w = h = 1; g_streamout_notarget++; }
    else if (!w) { g_skip[SK_NO_TARGET]++; return; }
    g_target_kx = kx;
    g_target_ky = ky;
    if (g_occl_open) g_occl_area = kx * ky;
    rprof::mark(rprof::kTargets);

    // textures must be uploaded before the render encoder opens
    static std::vector<uint32_t> indices;  // render thread only; keeps its capacity between draws
    MTLPrimitiveType ptype;
    // 16-bit indices of primitives Metal draws as they are: kept 16-bit (byte-swapped in a loop the compiler
    // vectorizes) instead of widened to 32 bits one call at a time. Half the upload, and the 16-bit
    // primitive-restart index stays 0xFFFF (widened, it became vertex 65535). WWHD_INDEX32=1: always widen.
    static const bool widen = getenv("WWHD_INDEX32") != nullptr;
    const bool idx16 = !widen && indexAddr && count && indexType != 1 && indexType != 9 &&
                       (prim == 1 || prim == 2 || prim == 3 || prim == 4 || prim == 6);
    if (idx16) {  // swapped straight into the upload pool at the draw (a commit in between recycles the pool)
        indices.clear();
        ptype = prim == 1 ? MTLPrimitiveTypePoint : prim == 2 ? MTLPrimitiveTypeLine : prim == 3 ? MTLPrimitiveTypeLineStrip
                : prim == 4 ? MTLPrimitiveTypeTriangle : MTLPrimitiveTypeTriangleStrip;
    } else if (!build_indices(prim, count, indexType, indexAddr, indices, ptype)) { g_skip[SK_PRIM]++; return; }
    rprof::mark(rprof::kIndices);
    g_draw_sampled = sampled;
    g_draw_sampled_n = nSampled;
    g_pt_ps = regs[mmSQ_PGM_START_PS] << 8;
    g_pt_ps_shader = ps;

    // a readback probe drawn from CPU textures: its pass and readback go to the probe queue (probe_begin),
    // so the DrawDone that reads it waits for this draw only, not the frame's GPU backlog
    const bool probeApart = probe_queue_on() && !noAttachments && !streamout && !g_occl_open && !capturing() && !pass_timing_on() &&
                            probe_draw_eligible(colors, depth, sampled, nSampled);
    if (probeApart) probe_begin(colors[0]->tex);
    struct ProbeEnd {
        Surface* s;
        ~ProbeEnd() { if (s) probe_draw_done(s); }
    } probeEnd{probeApart ? colors[0] : nullptr};
    if (!ensure_pass(colors, colorSlices, colorMips, depth, depthSlice, depthMip, noAttachments)) { g_skip[SK_PASS]++; return; }
    rprof::mark(rprof::kPass);
    TargetFormats tf;  // the pass's attachments (a merged pass can have more than the draw targets)
    for (int i = 0; i < 8; i++)
        if (R.passColor[i]) tf.color[i] = R.passColor[i]->format;
    if (R.passDepth) tf.depth = R.passDepth->format;
    id<MTLRenderPipelineState> pipe = get_pipeline(regs, vs, ps, fs, fsKey, tf);
    if (!pipe) { g_skip[SK_PIPE_COMPILING]++; return; }
    rprof::mark(rprof::kPipeline);
    id<MTLRenderCommandEncoder> enc = nil;  // calls go through the encoding thread's queue (q_*)
    bc_sync();
    if (g_bc.pipe != (__bridge const void*)pipe) {
        g_bc.pipe = (__bridge const void*)pipe;
        q_pipeline(pipe);
    }
    id<MTLDepthStencilState> dss = get_depth_state(regs, depth != nullptr);
    if (g_bc.depthState != (__bridge const void*)dss) {
        g_bc.depthState = (__bridge const void*)dss;
        q_depth_state(dss);
    }
    // fixed-function state in one record; the encoding thread sets only what changed
    RasterState rs;
    LATTE_DB_STENCILREFMASK sf;
    LATTE_DB_STENCILREFMASK_BF sb;
    uint32_t rf = regs[REGADDR::DB_STENCILREFMASK], rb = regs[REGADDR::DB_STENCILREFMASK_BF];
    memcpy(&sf, &rf, 4);
    memcpy(&sb, &rb, 4);
    rs.stencilFront = sf.get_STENCILREF_F();
    rs.stencilBack = sb.get_STENCILREF_B();
    memcpy(rs.blend, &regs[REGADDR::CB_BLEND_RED], sizeof rs.blend);

    // rasterizer
    LATTE_PA_SU_SC_MODE_CNTL pm;
    uint32_t pmr = regs[REGADDR::PA_SU_SC_MODE_CNTL];
    memcpy(&pm, &pmr, 4);
    bool cf = pm.get_CULL_FRONT(), cb = pm.get_CULL_BACK();
    if (cf && cb) { g_skip[SK_CULL]++; return; }
    rs.cull = (uint8_t)(cf ? MTLCullModeFront : cb ? MTLCullModeBack : MTLCullModeNone);
    rs.winding = (uint8_t)(pm.get_FRONT_FACE() == LATTE_PA_SU_SC_MODE_CNTL::E_FRONTFACE::CCW ? MTLWindingCounterClockwise : MTLWindingClockwise);
    if (pm.get_OFFSET_FRONT_ENABLED()) {
        rs.bias[0] = gx2::bitsf(regs[REGADDR::PA_SU_POLY_OFFSET_FRONT_OFFSET]);
        rs.bias[1] = gx2::bitsf(regs[REGADDR::PA_SU_POLY_OFFSET_FRONT_SCALE]) / 16.0f;
        rs.bias[2] = gx2::bitsf(regs[REGADDR::PA_SU_POLY_OFFSET_CLAMP]);
    } else {
        rs.bias[0] = rs.bias[1] = rs.bias[2] = 0;
    }
    LATTE_PA_CL_CLIP_CNTL clipCntl;
    uint32_t clipRaw = regs[REGADDR::PA_CL_CLIP_CNTL];
    memcpy(&clipCntl, &clipRaw, 4);
    bool zclip = !clipCntl.get_ZCLIP_FAR_DISABLE();
    rs.clip = (uint8_t)(zclip ? MTLDepthClipModeClip : MTLDepthClipModeClamp);

    // viewport and scissor
    float xs = gx2::bitsf(regs[REGADDR::PA_CL_VPORT_XSCALE]), xo = gx2::bitsf(regs[REGADDR::PA_CL_VPORT_XOFFSET]);
    float ys = gx2::bitsf(regs[REGADDR::PA_CL_VPORT_YSCALE]), yo = gx2::bitsf(regs[REGADDR::PA_CL_VPORT_YOFFSET]);
    float zs = gx2::bitsf(regs[REGADDR::PA_CL_VPORT_ZSCALE]), zo = gx2::bitsf(regs[REGADDR::PA_CL_VPORT_ZOFFSET]);
    bool halfZ = clipCntl.get_DX_CLIP_SPACE_DEF();
    MTLViewport vp{xo - xs, yo + ys, xs * 2.0f, ys * -2.0f, halfZ ? zo : zo - zs, zs + zo};
    vp.originX *= kx; vp.originY *= ky; vp.width *= kx; vp.height *= ky;
    rs.viewport = !noAttachments;
    rs.vp = vp;
    uint32_t tl = regs[REGADDR::PA_SC_GENERIC_SCISSOR_TL], br = regs[REGADDR::PA_SC_GENERIC_SCISSOR_BR];
    auto lo = [](uint32_t v, float k, uint32_t lim) { return std::min<uint32_t>((uint32_t)std::floor(v * k + 0.01f), lim); };
    auto hi = [](uint32_t v, float k, uint32_t lim) { return std::min<uint32_t>((uint32_t)std::ceil(v * k - 0.01f), lim); };
    uint32_t sx = lo(tl & 0x7FFF, kx, w), sy = lo((tl >> 16) & 0x7FFF, ky, h);
    uint32_t ex = hi(br & 0x7FFF, kx, w), ey = hi((br >> 16) & 0x7FFF, ky, h);
    float ax, ay;
    if (aspect::content_clip() && target_aspect_factors(regs[mmCB_COLOR0_TILE] & 0xFFFF, regs[mmCB_COLOR0_FRAG], ax, ay))
        aspect::panes::clip(w, h, ax, ay, sx, sy, ex, ey);
    if (noAttachments) {
        rs.scissor = MTLScissorRect{0, 0, 1, 1};
    } else {
        if (ex <= sx || ey <= sy) { g_skip[SK_SCISSOR]++; return; }
        rs.scissor = MTLScissorRect{sx, sy, ex - sx, ey - sy};
    }
    if (g_target_sync_copies != syncCopies)
        alias_census_draw(regs, prim, count, colors, depth, rs, w, h, g_target_sync_copies - syncCopies, g_target_sync_bytes - syncBytes);
    q_raster(rs);
    rprof::mark(rprof::kRecord);
    rprof::UploadKind vertexUploads(rprof::kUpVertex);

    // vertex buffers: small ones (UI, particles, dynamic geometry) are snapshotted like uniforms;
    // large static meshes are read from guest memory directly
    static const uint32_t kSnapshotLimit = getenv("WWHD_VB_SNAPSHOT") ? (uint32_t)atoi(getenv("WWHD_VB_SNAPSHOT")) : 256 * 1024;
    for (auto& g : fs->bufferGroups) {
        uint32_t addr = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + g.attributeBufferIndex * 7];
        uint32_t size = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + g.attributeBufferIndex * 7 + 1] + 1;
        uint32_t off = 0;
        id<MTLBuffer> b = guest_buffer(addr, &off);
        if (!b) continue;
        if (g_snapshot && size <= kSnapshotLimit) {
            Upload u = upload(mem::ptr(addr), size);
            bc_buffer(enc, true, u.buf, u.offset, GET_MTL_VERTEX_BUFFER_INDEX(g.attributeBufferIndex));
        } else {
            bc_buffer(enc, true, b, off, GET_MTL_VERTEX_BUFFER_INDEX(g.attributeBufferIndex));
        }
    }
    rprof::mark(rprof::kVertex);
    {
        rprof::UploadKind uploads(rprof::kUpUbo);  // Metal: uniform snapshots and bindings of both stages
        g_so = {};
        if (streamout && vs->dec->streamoutBufferWriteMask.any()) {
            // the shader writes guest memory directly: bind the GPU-visible guest range holding buffer 0
            g_so.active = true;
            g_so.vertsPerInstance = count;
            for (int b = 0; b < 4; b++) {
                if (!vs->dec->streamoutBufferWriteMask[b]) continue;
                uint32_t addr = (regs[mmVGT_STRMOUT_BUFFER_BASE_0 + b * 4] << 8) + regs[mmVGT_STRMOUT_BUFFER_OFFSET_0 + b * 4];
                uint32_t off = 0;
                id<MTLBuffer> gb = guest_buffer(addr, &off);
                if (!g_so.buf) g_so.buf = gb, g_so.bufBase = addr - off;
                g_so.base[b] = (sint32)(addr - g_so.bufBase);
                // debug (WWHD_WRITE_TRAP): stream-out into the trapped range (GPU writes don't fault)
                static const uint32_t trap = getenv("WWHD_WRITE_TRAP") ? (uint32_t)strtoul(getenv("WWHD_WRITE_TRAP"), nullptr, 16) : 0;
                const uint32_t soSize = regs[mmVGT_STRMOUT_BUFFER_SIZE_0 + b * 4] << 2;
                if (trap && addr <= trap + 0x300 && trap < addr + std::max<uint32_t>(soSize, 0x10000))
                    LOG("[wtrap] stream-out VS %08X buffer %d %08X size %X count %u frame %llu", regs[mmSQ_PGM_START_VS] << 8, b, addr, soSize,
                        count, (unsigned long long)R.frame);
            }
        }
        // debug (WWHD_MSL_PATCH): a patched shader can write values to buffer 30; logged at each swap
        static const bool debugValues = getenv("WWHD_MSL_PATCH") != nullptr || getenv("WWHD_MSL_PATCH_DIR") != nullptr;
        if (debugValues) {  // pixel shaders: buffer 30; vertex shaders: buffer 20 (30 and down are vertex streams)
            extern id<MTLBuffer> g_debug_values;
            if (!g_debug_values) g_debug_values = [R.device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
            bc_buffer(enc, false, g_debug_values, 0, 30);
            bc_buffer(enc, true, g_debug_values, 0, 20);
        }
        R.binding = true;
        bind_stage(enc, regs, vs, true, colors);
        bind_stage(enc, regs, ps, false, colors);
        R.binding = false;
    }
    rprof::mark(rprof::kUniforms);

    static uint64_t drawInFrame = 0, lastFrame = 0;
    if (lastFrame != R.frame) { lastFrame = R.frame; drawInFrame = 0; }
    uint64_t thisDraw = drawInFrame++;
    DLOG("[draw]   #%llu", (unsigned long long)thisDraw);
    DLOG("[draw]   -> target %ux%u fmt %lu depth %d (slice %u of %u) vp %.0f,%.0f %.0fx%.0f", w, h,
         colors[0] ? (unsigned long)colors[0]->fmt.pixel : 0, depth != nullptr, depthSlice, depth ? depth->slices : 0, vp.originX,
         vp.originY, vp.width, vp.height);
    if (idx16) {
        rprof::UploadKind uploads(rprof::kUpIndex);
        Upload idx16Buf = reserve(count * 2);
        const uint16_t* src = (const uint16_t*)(render::g_host_indices ? render::g_host_indices : mem::ptr(indexAddr));
        uint16_t* dst = (uint16_t*)((uint8_t*)idx16Buf.buf.contents + idx16Buf.offset);
        if (indexType == 0) memcpy(dst, src, (size_t)count * 2);
        else for (uint32_t i = 0; i < count; i++) dst[i] = __builtin_bswap16(src[i]);
        q_draw_indexed(ptype, count, MTLIndexTypeUInt16, idx16Buf.buf, idx16Buf.offset, instances, (int32_t)baseVertex,
                       render::g_base_instance);
    } else if (indices.empty()) {
        q_draw(ptype, baseVertex, count, instances);
    } else {
        rprof::UploadKind uploads(rprof::kUpIndex);
        Upload u = upload(indices.data(), (uint32_t)(indices.size() * 4));
        q_draw_indexed(ptype, (uint32_t)indices.size(), MTLIndexTypeUInt32, u.buf, u.offset, instances, (int32_t)baseVertex,
                       render::g_base_instance);  // [[instance_id]] includes it
    }
    if (g_so.active) {
        // later draws (and the CPU) read what was written; advance each buffer's write offset as the GPU
        // would: vertices x stride, bounded by the buffer (Cemu: LatteStreamout_FinishDrawcall)
        q_vertex_barrier();
        for (int b = 0; b < 4; b++) {
            if (!vs->dec->streamoutBufferWriteMask[b]) continue;
            uint32_t* r = (uint32_t*)regs;
            uint32_t stride = regs[mmVGT_STRMOUT_VTX_STRIDE_0 + b * 4] << 2, size = regs[mmVGT_STRMOUT_BUFFER_SIZE_0 + b * 4] << 2;
            uint32_t& offset = r[mmVGT_STRMOUT_BUFFER_OFFSET_0 + b * 4];
            uint32_t written = count * instances * stride, room = offset < size ? size - offset : 0;
            offset += std::min(written, room);
        }
        g_streamout_draws++;
        g_so = {};
    }
    for (int i = 0; i < 8; i++)
        if (colors[i] && regs[mmCB_COLOR0_BASE + i]) g_target_drawn[regs[mmCB_COLOR0_BASE + i]].drawn(R.frame);
    if (depth && regs[mmDB_DEPTH_BASE]) g_target_drawn[regs[mmDB_DEPTH_BASE]].drawn(R.frame);
    // debug: WWHD_DUMP_DRAWS=frame:i,j,k dumps color target 0 after those draws
    static uint64_t dumpFrame = ~0ull;
    static std::set<uint64_t> dumpDraws = [] {
        std::set<uint64_t> d;
        if (const char* e = getenv("WWHD_DUMP_DRAWS")) {
            char* p;
            dumpFrame = strtoull(e, &p, 10);
            while (*p == ':' || *p == ',') { p++; d.insert(strtoull(p, &p, 10)); }
        }
        return d;
    }();
    // debug: WWHD_TRACE_PS=addr[:first-last] logs one compact line per matching draw (cheap enough to keep timing)
    static uint32_t tracePS = 0;
    static uint64_t traceFrom = 0, traceTo = ~0ull;
    static bool traceInit = [] {
        if (const char* e = getenv("WWHD_TRACE_PS")) {
            char* p;
            tracePS = (uint32_t)strtoul(e, &p, 16);
            if (*p == ':') { traceFrom = strtoull(p + 1, &p, 10); traceTo = *p == '-' ? strtoull(p + 1, nullptr, 10) : traceFrom; }
        }
        return true;
    }();
    if ((tracePS && R.frame >= traceFrom && R.frame <= traceTo && (regs[mmSQ_PGM_START_PS] << 8) == tracePS) ||
        (capturing() && count <= 6)) {
        uint32_t vb = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START];
        uint32_t stride = (regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + 2] >> 11) & 0xFFFF;
        char line[4096];
        int n = snprintf(line, sizeof line, "[trace] f%llu #%llu tex %08X vb %08X v0 %.1f,%.1f v1 %.1f,%.1f v2 %.1f,%.1f v3 %.1f,%.1f |",
                         (unsigned long long)R.frame, (unsigned long long)thisDraw, regs[REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS + 2] << 8, vb,
                         bitsf_(ld32(vb)), bitsf_(ld32(vb + 4)), bitsf_(ld32(vb + stride)), bitsf_(ld32(vb + stride + 4)),
                         bitsf_(ld32(vb + 2 * stride)), bitsf_(ld32(vb + 2 * stride + 4)), bitsf_(ld32(vb + 3 * stride)),
                         bitsf_(ld32(vb + 3 * stride + 4)));
        int k = 0;
        for (auto& e : vs->dec->list_remappedUniformEntries_register) {
            if (k++ >= 4) break;
            const float* f = (const float*)&regs[mmSQ_ALU_CONSTANT0_0 + 0x400 + e.indexOffset / 4];
            n += snprintf(line + n, sizeof line - n, " r%X(%.3f %.3f %.3f %.3f)", e.indexOffset, f[0], f[1], f[2], f[3]);
        }
        for (auto& g : vs->dec->list_remappedUniformEntries_bufferGroups) {
            uint32_t addr = regs[mmSQ_VTX_UNIFORM_BLOCK_START + g.kcacheBankIdOffset / 4];
            for (auto& e : g.entries) {
                if (k++ >= 4) break;
                const float* f = (const float*)mem::ptr(addr + e.indexOffset);
                n += snprintf(line + n, sizeof line - n, " u%08X+%X(%.3f %.3f %.3f %.3f)", addr, e.indexOffset, f[0], f[1], f[2], f[3]);
            }
        }
        // pixel shader remapped uniforms (index: value) too
        n += snprintf(line + n, sizeof line - n, " | PS:");
        for (auto& e : ps->dec->list_remappedUniformEntries_register) {
            if (n > (int)sizeof line - 80) break;
            const float* f = (const float*)&regs[mmSQ_ALU_CONSTANT0_0 + e.indexOffset / 4];
            n += snprintf(line + n, sizeof line - n, " [%u]%.3f,%.3f,%.3f,%.3f", e.mappedIndexOffset / 16, f[0], f[1], f[2], f[3]);
        }
        for (auto& g : ps->dec->list_remappedUniformEntries_bufferGroups) {
            uint32_t addr = regs[mmSQ_PS_UNIFORM_BLOCK_START + g.kcacheBankIdOffset / 4];
            for (auto& e : g.entries) {
                if (n > (int)sizeof line - 80) break;
                const float* f = (const float*)mem::ptr(addr + e.indexOffset);
                n += snprintf(line + n, sizeof line - n, " [%u]%.4f,%.4f,%.4f,%.4f", e.mappedIndexOffset / 16, f[0], f[1], f[2], f[3]);
            }
        }
        if (capturing()) dlog("%s", line); else LOG("%s", line);
    }
    static uint32_t dumpPS = getenv("WWHD_DUMP_PS") ? (uint32_t)strtoul(getenv("WWHD_DUMP_PS"), nullptr, 16) : 0;
    bool psMatch = dumpPS && log_this_frame() && (regs[mmSQ_PGM_START_PS] << 8) == dumpPS;
    if (psMatch) {
        g_log_uniforms = true;  // both stages' remapped uniforms in draws.log (bind_stage)
        uint32_t vb = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START];
        uint32_t stride = (regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + 2] >> 11) & 0xFFFF;
        LOG("[dbg] vb %08X stride %u: (%f %f %f) (%f %f %f) (%f %f %f)", vb, stride, bitsf_(ld32(vb)), bitsf_(ld32(vb + 4)),
            bitsf_(ld32(vb + 8)), bitsf_(ld32(vb + stride)), bitsf_(ld32(vb + stride + 4)), bitsf_(ld32(vb + stride + 8)),
            bitsf_(ld32(vb + 2 * stride)), bitsf_(ld32(vb + 2 * stride + 4)), bitsf_(ld32(vb + 2 * stride + 8)));
        bool dx9 = regs[REGADDR::SQ_CONFIG] & 1;
        LOG("[dbg] dx9consts=%d cull=%08X remapped entries reg=%zu bufgroups=%zu idx %u@%08X first idx %u %u %u", dx9,
            regs[REGADDR::PA_SU_SC_MODE_CNTL], vs->dec->list_remappedUniformEntries_register.size(),
            vs->dec->list_remappedUniformEntries_bufferGroups.size(), indexType, indexAddr, ld16(indexAddr), ld16(indexAddr + 2), ld16(indexAddr + 4));
        for (auto& g : vs->dec->list_remappedUniformEntries_bufferGroups) {
            uint32_t addr = regs[mmSQ_VTX_UNIFORM_BLOCK_START + g.kcacheBankIdOffset / 4];
            for (auto& e : g.entries) {
                const float* f = (const float*)mem::ptr(addr + e.indexOffset);
                LOG("[dbg]   ubo %08X+%X: %f %f %f %f", addr, e.indexOffset, f[0], f[1], f[2], f[3]);
            }
        }
        for (auto& e : vs->dec->list_remappedUniformEntries_register) {
            const float* f = (const float*)&regs[mmSQ_ALU_CONSTANT0_0 + 0x400 + e.indexOffset / 4];
            LOG("[dbg]   reg +%X: %f %f %f %f", e.indexOffset, f[0], f[1], f[2], f[3]);
        }
        void dump_texture(id<MTLTexture>, const char*, bool, bool);
        char name[64];
        snprintf(name, sizeof name, "ps_%08X_%llu.png", dumpPS, (unsigned long long)thisDraw);
        for (auto* c : colors) if (c) { dump_texture(c->tex, name, false, false); break; }
    }
    // F12 capture: the main depth buffer's (and the probed address's) value at the screen centre after every draw that has it bound
    // (captures/<time>/depthprobe.log: draw, shaders, value), to find which draw writes a surface there.
    // Ends the pass after each such draw in the captured frame only.
    if (capturing() && depth && depth->tex && ((depth->width == 1280 && depth->height == 720) || depth->addr == probe_addr()) &&
        !depth->tex.isFramebufferOnly) {
        static id<MTLBuffer> probe = nil;
        static uint32_t slot = 0;
        static uint64_t probeFrame = ~0ull;
        if (!probe) probe = [R.device newBufferWithLength:8192 * 16 options:MTLResourceStorageModeShared];
        if (probeFrame != R.frame) { probeFrame = R.frame; slot = 0; }
        if (slot < 8192) {
            const MTLPixelFormat pf = depth->tex.pixelFormat;
            const bool d32 = pf == MTLPixelFormatDepth32Float || pf == MTLPixelFormatDepth32Float_Stencil8;
            const bool d16 = pf == MTLPixelFormatDepth16Unorm;
            if (d32 || d16) {
                end_encoder();
                id<MTLBlitCommandEncoder> b = [command_buffer() blitCommandEncoder];
                const uint32_t off = slot++ * 16;
                [b copyFromTexture:depth->tex sourceSlice:depthSlice sourceLevel:0
                      sourceOrigin:MTLOriginMake(depth->tex.width / 2, depth->tex.height / 2, 0) sourceSize:MTLSizeMake(1, 1, 1)
                          toBuffer:probe destinationOffset:off destinationBytesPerRow:16 destinationBytesPerImage:16
                           options:pf == MTLPixelFormatDepth32Float_Stencil8 ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
                [b endEncoding];
                // the probed depth attachment, whole, once per capture at its first draw (raw floats, row-major)
                static std::string dumpedDir;
                if (depth->addr == probe_addr() && dumpedDir != g_capture_dir) {
                    dumpedDir = g_capture_dir;
                    const NSUInteger dw = depth->tex.width, dh = depth->tex.height;
                    id<MTLBuffer> full = [R.device newBufferWithLength:dw * dh * 4 options:MTLResourceStorageModeShared];
                    id<MTLBlitCommandEncoder> fb = [command_buffer() blitCommandEncoder];
                    [fb copyFromTexture:depth->tex sourceSlice:depthSlice sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                             sourceSize:MTLSizeMake(dw, dh, 1) toBuffer:full destinationOffset:0 destinationBytesPerRow:dw * 4
                  destinationBytesPerImage:dw * dh * 4
                                options:pf == MTLPixelFormatDepth32Float_Stencil8 ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
                    [fb endEncoding];
                    char fn[300];
                    snprintf(fn, sizeof fn, "%s/depthattach_%08X_draw%llu_%lux%lu.raw", g_capture_dir.c_str(), depth->addr,
                             (unsigned long long)thisDraw, (unsigned long)dw, (unsigned long)dh);
                    std::string fns = fn;
                    [command_buffer() addCompletedHandler:^(id<MTLCommandBuffer>) {
                        if (FILE* f = fopen(fns.c_str(), "wb")) { fwrite(full.contents, 1, dw * dh * 4, f); fclose(f); }
                    }];
                }
                std::string file = g_capture_dir + "/depthprobe.log";
                char meta[200];
                snprintf(meta, sizeof meta, "draw %llu VS %08X PS %08X count %u DB %08X tex %lux%lu depthctl %08X CB0 %08X",
                         (unsigned long long)thisDraw, regs[mmSQ_PGM_START_VS] << 8, regs[mmSQ_PGM_START_PS] << 8, count, depth->addr,
                         (unsigned long)depth->tex.width, (unsigned long)depth->tex.height, regs[REGADDR::DB_DEPTH_CONTROL],
                         regs[mmCB_COLOR0_BASE]);
                std::string m = meta;
                id<MTLBuffer> pb = probe;
                [command_buffer() addCompletedHandler:^(id<MTLCommandBuffer>) {
                    const uint8_t* p = (const uint8_t*)pb.contents + off;
                    float v;
                    if (d16) v = *(const uint16_t*)p / 65535.0f;
                    else memcpy(&v, p, 4);
                    if (FILE* f = fopen(file.c_str(), "a")) { fprintf(f, "%s depth %.7f\n", m.c_str(), v); fclose(f); }
                }];
            }
        }
    }
    // F12 capture: colour probe (WWHD_PROBE_ADDR, default F45C6000, at WWHD_PROBE_XY, default 0.5,0.5): the
    // surface's raw texel after every draw that renders into it (captures/<time>/colorprobe.log)
    if (!g_probe_reads.empty()) {
        for (auto& r : g_probe_reads) probe_surface(r.s, r.slice, r.mip, (r.what + " (draw " + std::to_string(thisDraw) + ")").c_str());
        g_probe_reads.clear();
    }
    bool probeTarget = false;  // renders into the probed surface: its programs' MSL is saved below
    if (capturing())
        for (int i = 0; i < 8; i++)
            if (colors[i] && colors[i]->addr == probe_addr()) {
                probeTarget = true;
                char what[160];
                snprintf(what, sizeof what, "draw %llu VS %08X PS %08X count %u as CB%d", (unsigned long long)thisDraw,
                         regs[mmSQ_PGM_START_VS] << 8, regs[mmSQ_PGM_START_PS] << 8, count, i);
                probe_surface(colors[i], colorSlices[i], colorMips[i], what);
            }
    if (capturing() && count <= 6 && colors[0]) {  // full-screen pass
        void dump_texture(id<MTLTexture>, const char*, bool, bool);
        char name[160];
        snprintf(name, sizeof name, "%s/draw_%04llu_PS%08X_CB%08X.png", g_capture_dir.c_str(), (unsigned long long)thisDraw,
                 regs[mmSQ_PGM_START_PS] << 8, regs[mmCB_COLOR0_BASE]);
        dump_texture(colors[0]->tex, name, false, false);
        // and what it read: each sampled texture (once per capture) and the pixel shader's MSL
        static std::set<std::string> done;
        static std::string doneDir;
        if (doneDir != g_capture_dir) { done.clear(); doneDir = g_capture_dir; }
        // the inputs of full-screen passes at screen size, raw (NaN and every level visible) as they are at this draw
        if (colors[0]->width >= 1280) {
            end_encoder();
            char pre[200];
            snprintf(pre, sizeof pre, "%s/in_%04llu_", g_capture_dir.c_str(), (unsigned long long)thisDraw);
            for (int k = 0; k < g_draw_sampled_n; k++) {
                Surface* t = g_draw_sampled[k];
                if (t && t->tex && !t->fmt.compressed && !t->fmt.depth && t->tex.width * t->tex.height <= 2560u * 1440u)
                    dump_full_now({t->tex, t->addr, t->format, t->fmt.hostBytesPerBlock}, pre);
            }
        }
        for (int k = 0; k < g_draw_sampled_n; k++) {
            Surface* t = g_draw_sampled[k];
            if (!t || !t->tex) continue;
            snprintf(name, sizeof name, "%s/tex_%08X_f%X_%lux%lu.png", g_capture_dir.c_str(), t->addr, t->format,
                     (unsigned long)t->tex.width, (unsigned long)t->tex.height);
            if (done.insert(name).second) dump_texture(t->tex, name, false, false);
        }
        snprintf(name, sizeof name, "%s/ps_%08X.metal", g_capture_dir.c_str(), regs[mmSQ_PGM_START_PS] << 8);
        if (done.insert(name).second) {
            if (ps->dec && ps->dec->strBuf_shaderSource) {
                if (FILE* f = fopen(name, "w")) { fputs(ps->dec->strBuf_shaderSource->c_str(), f); fclose(f); }
            } else {  // the source was released after compiling: translate the program again for the capture
                const uint32_t addr = regs[mmSQ_PGM_START_PS] << 8, size = regs[mmSQ_PGM_START_PS + 1] << 3;
                Shader probe;
                const bool wasDefer = g_defer_compiles;
                g_defer_compiles = true;  // translate only
                translate_shader(&probe, regs, false, nullptr, program_hash(addr, size) ^ 0x2222, addr, size, false);
                g_defer_compiles = wasDefer;
                if (!g_deferred_shaders.empty() && g_deferred_shaders.back() == &probe) g_deferred_shaders.pop_back();
                if (probe.dec && probe.dec->strBuf_shaderSource)
                    if (FILE* f = fopen(name, "w")) { fputs(probe.dec->strBuf_shaderSource->c_str(), f); fclose(f); }
            }
        }
    }
    // vertex shaders that fetch textures (grass, terrain) and their pixel shaders: MSL, translated again
    // when the source was released after compiling
    // capture: also the textures of WWHD_DUMP_PS's draws, once each
    if (capturing() && dumpPS && (regs[mmSQ_PGM_START_PS] << 8) == dumpPS) {
        void dump_texture(id<MTLTexture>, const char*, bool, bool);
        static std::set<std::string> done;
        static std::string doneDir;
        if (doneDir != g_capture_dir) { done.clear(); doneDir = g_capture_dir; }
        for (int k = 0; k < g_draw_sampled_n; k++) {
            Surface* t = g_draw_sampled[k];
            if (!t || !t->tex) continue;
            char name[200];
            snprintf(name, sizeof name, "%s/tex_%08X_f%X_%lux%lu.png", g_capture_dir.c_str(), t->addr, t->format,
                     (unsigned long)t->tex.width, (unsigned long)t->tex.height);
            if (done.insert(name).second) dump_texture(t->tex, name, false, false);
        }
    }
    if (capturing() && ((vs->dec && vs->dec->textureUnitListCount > 0) || probeTarget)) {
        static std::set<std::string> done;
        static std::string doneDir;
        if (doneDir != g_capture_dir) { done.clear(); doneDir = g_capture_dir; }
        for (int stage = 0; stage < 2; stage++) {
            const bool vert = stage == 0;
            Shader* sh = vert ? vs : ps;
            const uint32_t reg = vert ? mmSQ_PGM_START_VS : mmSQ_PGM_START_PS;
            const uint32_t addr = regs[reg] << 8, size = regs[reg + 1] << 3;
            char name[200];
            snprintf(name, sizeof name, "%s/%s_%08X.metal", g_capture_dir.c_str(), vert ? "vs" : "ps", addr);
            if (!done.insert(name).second) continue;
            std::string src;
            if (sh && sh->dec && sh->dec->strBuf_shaderSource) src = sh->dec->strBuf_shaderSource->c_str();
            else {
                Shader probe;
                const bool wasDefer = g_defer_compiles;
                g_defer_compiles = true;  // translate only
                translate_shader(&probe, regs, vert, vert ? fs : nullptr, program_hash(addr, size) ^ 0x3333, addr, size, false);
                g_defer_compiles = wasDefer;
                if (!g_deferred_shaders.empty() && g_deferred_shaders.back() == &probe) g_deferred_shaders.pop_back();
                if (probe.dec && probe.dec->strBuf_shaderSource) src = probe.dec->strBuf_shaderSource->c_str();
            }
            if (FILE* f = fopen(name, "w")) { fputs(src.empty() ? "// not translated\n" : src.c_str(), f); fclose(f); }
        }
    }
    if (R.frame == dumpFrame && dumpDraws.count(thisDraw)) {
        void dump_texture(id<MTLTexture>, const char*, bool, bool);
        char name[64];
        snprintf(name, sizeof name, "draw_%llu_%llu.png", (unsigned long long)R.frame, (unsigned long long)thisDraw);
        for (auto* c : colors) if (c) { dump_texture(c->tex, name, false, false); break; }
        if (depth) {
            snprintf(name, sizeof name, "draw_%llu_%llu_depth.png", (unsigned long long)R.frame, (unsigned long long)thisDraw);
            dump_texture(depth->tex, name, false, false);
        }
    }
}

// ---------------------------------------------------------------- shader head start hooks (shader_headstart.mm)
// Translate one program from a head-start record: regs hold its state, with the program (and the
// fetch shader) already placed in guest memory. Not recorded into the user cache. compileNow starts
// the Metal compile right away instead of deferring it to first use.
bool headstart_translate(const uint32_t* regs, bool vertex, bool compileNow) {
    bool replaying = g_cache_replaying, defer = g_defer_compiles;
    g_cache_replaying = true;
    g_defer_compiles = !compileNow;
    uint64_t fsKey = 0;
    LatteFetchShader* fs = vertex ? get_fetch_shader(regs, &fsKey) : nullptr;
    if (fs) g_fetch.emplace(fetch_wide_key(regs), FetchShaderEntry{fs, fsKey});  // its name in older head starts
    Shader* s = (!vertex || fs) ? get_shader_uncached(regs, vertex, fs, fsKey) : nullptr;
    if (s && compileNow) compile_deferred(s);
    g_cache_replaying = replaying;
    g_defer_compiles = defer;
    return s && s->state != CS_FAILED;
}

// Metal compiles (shaders and pipelines) that haven't finished yet
size_t headstart_compiling() { return std::max(0, g_compiles_in_flight.load()); }

// queue a head-start pipeline recipe (a raw kRecPipeline record); built like the user cache's, once
// its shaders are compiled
bool headstart_queue_pipeline(const uint8_t* raw, size_t size) {
    if (size != sizeof(PipelineRecipe)) return false;
    PipelineRecipe r;
    memcpy(&r, raw, size);
    if (g_known_pipelines.insert(hash_bytes(raw, size)).second) g_pending_pipelines.push_back(r);
    return true;
}

// `--prepare-shaders` (shader_headstart.mm): the two shaders and the pipeline of one draw whose registers are
// in regs, with its programs and fetch shader in guest memory and its targets' surface formats (color[8],
// depth). Translated now; compiled now with compileNow, the pipeline queued like a recorded recipe. dump: the
// keys, as --shader-cache-report writes them.
bool headstart_draw(const uint32_t* regs, const uint32_t* formats, bool compileNow, FILE* dump) {
    const bool replaying = g_cache_replaying, defer = g_defer_compiles;
    g_cache_replaying = true;
    g_defer_compiles = true;
    uint64_t fsKey = 0;
    LatteFetchShader* fs = get_fetch_shader(regs, &fsKey);
    Shader* vs = fs ? get_shader_uncached(regs, true, fs, fsKey) : nullptr;
    Shader* ps = fs ? get_shader_uncached(regs, false, fs, fsKey) : nullptr;
    const bool ok = vs && ps && vs->state != CS_FAILED && ps->state != CS_FAILED;
    if (ok) {
        g_fetch.emplace(fetch_wide_key(regs), FetchShaderEntry{fs, fsKey});
        for (Shader* s : {vs, ps})
            if (compileNow && s->state == CS_DEFERRED) compile_deferred(s);
        PipelineRecipe r{};
        r.vsKey = vs->key, r.psKey = ps->key, r.fsKey = fsKey;
        for (int i = 0; i < 8; i++) r.tf.color[i] = formats[i], r.blend[i] = regs[REGADDR::CB_BLEND0_CONTROL + i];
        r.tf.depth = formats[8];
        r.colorControl = regs[REGADDR::CB_COLOR_CONTROL];
        r.targetMask = regs[REGADDR::CB_TARGET_MASK];
        uint32_t words[16];
        for (int i = 0; i < 16; i++) words[i] = regs[mmSQ_VTX_ATTRIBUTE_BLOCK_START + i * 7 + 2];
        recipe_strides(r, words, fs);
        if (g_known_pipelines.insert(hash_bytes(&r, sizeof r)).second) {
            g_pending_pipelines.push_back(r);
            if (dump) {
                fprintf(dump, "pipeline %016llx %016llx %016llx", (unsigned long long)r.vsKey, (unsigned long long)r.psKey, (unsigned long long)r.fsKey);
                const uint32_t* w = (const uint32_t*)&r;
                for (size_t i = offsetof(PipelineRecipe, tf) / 4; i < sizeof r / 4; i++) fprintf(dump, " %x", w[i]);
                fputc('\n', dump);
            }
        }
    }
    g_cache_replaying = replaying;
    g_defer_compiles = defer;
    return ok;
}

// `--warm-shaders`: build the queued pipelines whose shaders are compiled, keeping at most
// maxInFlight compiles running. Returns the number still queued (waiting for their shaders).
size_t headstart_build_pipelines(int maxInFlight, size_t& built, size_t& dropped) {
    build_pending_pipelines(INT_MAX, maxInFlight);
    built = g_recipes_built;
    dropped = g_recipes_dropped;
    return g_pending_pipelines.size();
}

// `wwhd --shader-cache-report`: replay the shader cache (WWHD_SHADER_CACHE, or the user's) and the
// head start as a launch does, without compiling, building or writing anything, and print what they
// hold: shaders by stage, fetch shaders, and the distinct pipelines the queued recipes name. With
// WWHD_WIDE_FETCH_KEYS=1 the same file is counted under the old fetch keys.
int cache_report() {
    g_cache_report = true;
    if (const char* dump = getenv("WWHD_REPORT_DUMP")) g_report_dump = fopen(dump, "w");
    cache_load();
    size_t vs = 0, ps = 0, failed = 0, srcBytes = 0;
    std::unordered_set<const Shader*> seen;
    for (auto& [k, sh] : g_shaders) {
        if (!sh || !seen.insert(sh).second) continue;
        if (!sh->dec) { failed++; continue; }
        (sh->dec->shaderType == LatteConst::ShaderType::Vertex ? vs : ps)++;
        if (sh->dec->strBuf_shaderSource) srcBytes += sh->dec->strBuf_shaderSource->getLen();
    }
    std::unordered_set<const LatteFetchShader*> fetch;
    size_t manual = 0;
    for (auto& [k, e] : g_fetch)
        if (e.fs && fetch.insert(e.fs).second && e.fs->mtlFetchVertexManually) manual++;
    std::unordered_set<uint64_t> pipelines;
    std::unordered_set<uint64_t> pairs;
    size_t unresolved = 0;
    static std::vector<uint32_t> regs(0x10000);
    for (const PipelineRecipe& r : g_pending_pipelines) {
        auto vi = g_shaders.find(r.vsKey), pi = g_shaders.find(r.psKey);
        auto fi = g_fetch.find(r.fsKey);
        if (vi == g_shaders.end() || pi == g_shaders.end() || fi == g_fetch.end() || !fi->second.fs) { unresolved++; continue; }
        for (int k = 0; k < 8; k++) regs[REGADDR::CB_BLEND0_CONTROL + k] = r.blend[k];
        regs[REGADDR::CB_COLOR_CONTROL] = r.colorControl;
        FormatInfo cfmt[8], dfmt;
        for (int i = 0; i < 8; i++)
            if (r.tf.color[i]) cfmt[i] = format_info(r.tf.color[i], false);
        if (r.tf.depth) dfmt = format_info(r.tf.depth, true);
        pipelines.insert(pipeline_key(regs.data(), vi->second, pi->second, fi->second.key, r.tf, cfmt, dfmt, r.targetMask));
        Shader* pair[2] = {vi->second, pi->second};
        pairs.insert(hash_bytes(pair, sizeof pair));
        if (g_report_dump) {
            fprintf(g_report_dump, "pipeline %016llx %016llx %016llx", (unsigned long long)vi->second->key, (unsigned long long)pi->second->key,
                    (unsigned long long)fi->second.key);
            const uint32_t* w = (const uint32_t*)&r;
            for (size_t i = offsetof(PipelineRecipe, tf) / 4; i < sizeof r / 4; i++) fprintf(g_report_dump, " %x", w[i]);
            fputc('\n', g_report_dump);
        }
    }
    if (g_report_dump) fclose(g_report_dump);
    if (g_key_checks)
        LOG("[gfx shader key] %llu recorded states translated again and compared with the shader they share, %llu violations",
            (unsigned long long)g_key_checks, (unsigned long long)g_key_violations);
    LOG("[cache report] %s fetch keys: %zu shaders (%zu vertex, %zu pixel, %zu failed; %zu names; %.0f MiB of source), "
        "%zu fetch shaders of %zu fetch programs (%zu fetch in the shader), %zu recipes queued -> %zu pipelines over %zu shader pairs "
        "(%zu unresolved); replay %.0f ms",
        wide_fetch_keys() ? "wide" : "narrow", vs + ps + failed, vs, ps, failed, g_shaders.size(), srcBytes / 1048576.0, fetch.size(),
        g_fetch_programs.size(), manual, g_pending_pipelines.size(), pipelines.size(), pairs.size(), unresolved,
        g_launch_stats.replay_ms);
    return 0;
}

}  // namespace gfx

int gfx_cache_report() { return gfx::cache_report(); }  // main.cpp: --shader-cache-report
