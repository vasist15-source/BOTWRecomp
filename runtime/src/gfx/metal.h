#include <atomic>
// Metal renderer internals (Objective-C++).
#pragma once
#include <unordered_set>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "formats.h"
#include "texture_churn.h"
#include "texture_pieces.h"

// A class newer than the kit's deployment target (macOS 13), for use inside its @available block: looked
// up by name when the game runs. A direct reference ([MTL4CompilerDescriptor new]) is a weak import, which
// the player's own SDK must still have when the installer links the game (0.1.7 named macOS 26 classes,
// and a macOS 15 SDK could not link it). sizeof checks the name at compile time without referencing the
// class; tools/release/botw_dmg.py refuses a kit with weak imports.
#define NEWER_CLASS(name) ((void)sizeof(name*), NSClassFromString(@#name))

namespace gfx {
// layers of a texture (array slices, cube faces): render-pass slice, blit and upload indices
inline NSUInteger layer_count(id<MTLTexture> t) {
    switch (t.textureType) {
    case MTLTextureType3D: return 1;
    case MTLTextureTypeCube: return 6;
    case MTLTextureTypeCubeArray: return 6 * std::max<NSUInteger>(t.arrayLength, 1);
    default: return std::max<NSUInteger>(t.arrayLength, 1);
    }
}
void peek_z(const uint32_t*, uint32_t);

// Texture cache after Cemu's (Cafe/HW/Latte/Core/LatteTexture*.cpp, MPL-2.0): a Surface is one host
// texture for one guest surface definition (address, size, pitch, format, tile mode, its mip levels and
// slices). What draws sample and render to are views into it (a mip and slice range, TexView). Surfaces
// that share guest memory at the same layout are related (TexRelation) and copy each other's GPU-written
// slices when used. metal_surfaces.mm.
struct Surface;
void note_surface_range(Surface* s, uint32_t addr, uint32_t size);
void forget_surface_ranges(Surface* s);  // metal_main.mm: the surface is being deleted
// staging memory from the upload pool (metal_draw.mm), filled by the caller
id<MTLBuffer> upload_reserve(uint32_t size, uint32_t* offset, uint8_t** ptr);

struct TexView {
    Surface* tex = nullptr;
    uint32_t firstMip = 0, numMip = 1, firstSlice = 0, numSlice = 1;
    uint32_t format = 0, dim = 1;  // E_GX2SURFFMT (always the texture's), E_DIM
    std::vector<uint32_t> keys, keysNoRes;  // view lookup buckets it is registered in
};
// one slice of one mip level: its guest memory and when the GPU last wrote it
struct SliceMip {
    uint32_t addrStart = 0, addrEnd = 0, subIndex = 0, pitch = 0, tileMode = 0;
    uint32_t slice = 0, mip = 0;
    Surface* tex = nullptr;
    uint64_t lastDynamicUpdate = 0;
    std::vector<std::pair<Surface*, SliceMip*>> overlaps;  // other surfaces' slices overlapping this memory at an offset
};
// sub is the same memory as base's (baseSlice, baseMip) onward, at a compatible layout
struct TexRelation {
    Surface* base;
    Surface* sub;
    uint32_t baseSlice, baseMip, sliceCount, mipCount;
};

struct Surface {
    id<MTLTexture> tex = nil;
    uint32_t addr = 0, mipAddr = 0;
    uint32_t width = 0, height = 0, slices = 1, pitch = 0, mips = 1;
    uint32_t format = 0;       // E_GX2SURFFMT
    uint32_t dim = 1;          // E_DIM
    uint32_t tileMode = 0;     // E_HWTILEMODE
    uint32_t swizzle = 0;      // pipe/bank swizzle bits (address & 0x700)
    uint32_t lastRenderTargetSwizzle = 0;
    bool isDepth = false;
    bool gpuWritten = false;   // contents produced by the GPU; never reload from guest memory
    uint64_t lastWriteFrame = 0;  // frame of the last GPU write (save states keep the ones not redrawn every frame)
    uint64_t writeSeq = 0;     // the latest GPU write event (next_write_seq) of any of its slices
    uint64_t writtenBackSeq = 0;  // writeSeq when last written back to guest memory (linear surfaces)
    uint64_t texCmdSeq = 0;    // main command buffer (cmd_seq) of the latest upload/copy into tex (readback probes)
    bool probeFromGpu = false; // 1x1 linear target last drawn from a GPU-written texture: not a CPU readback probe
    uint64_t contentHash = 0;  // hash of all guest bytes (every level) at the last check
    uint64_t lastCheckedFrame = ~0ull;
    uint64_t sparseHash = 0;   // fallback without write tracking: cheap per-frame sampled check
    uint32_t dataSize = 0;     // base level size in guest memory
    bool dirty = true;         // new, or invalidated by the game: do a full check
    // CPU textures: guest ranges of all levels (base first) and the write stamp (write_watch.h) they
    // were armed with at the last full check; no newer stamp on their pages = unchanged. Both kinds of
    // check use the watch (texture_churn.h): a texture rewritten at nearly every check is dynamic for a
    // while, its pages unarmed and hashed at every check.
    std::vector<std::pair<uint32_t, uint32_t>> levelRanges;
    texchurn::Watch watch;
    bool watched = false;
    // the levels' slices as pieces hashed in chunks (texture_pieces.h): a check after writes to its armed
    // pages re-hashes the chunks written and uploads the pieces that changed. Cleared with levelRanges.
    texpieces::Table pieces;
    // since the last churn report (WWHD_LOG_TEXCHURN=1, the texture A/Bs): checks (forced: new, invalidated
    // or written by our own copy), those after writes to its armed pages (pages written in all, how many
    // of them only at a level's first or last page), checks that left it unarmed, content changes, bytes
    // hashed; checks that hashed only the chunks written (partial), pieces they uploaded, bytes decoded
    // and uploaded (every upload)
    struct ChurnCounts { uint32_t checks, forced, writeChecks, pages, edgeOnly, unarmed, changes, partial, pieces; uint64_t bytes, upBytes; } cc{};
    // GPU-written surfaces outside MEM1: guest memory hash when watched, so a CPU write reloads them (Cemu)
    bool gpuWatched = false;
    uint64_t gpuRamHash = 0;
    FormatInfo fmt;
    // internal resolution: width/height above are the guest's (logical) size, used for every lookup and
    // guest-memory computation; the texture may be larger. sx/sy = texture size / logical size.
    float scale = 1.0f;        // the resolution factor the texture was made for
    float ax = 1.0f, ay = 1.0f;  // ... and the aspect-ratio factors (screen-shaped targets, metal_surfaces.mm)
    float sx = 1.0f, sy = 1.0f;
    float minScale = 0.0f;  // at least this factor: a depth buffer drawn with colour targets scaled more (match_depth_scale)
    bool aspectMatched = false;  // takes the aspect ratio's factors: a depth buffer drawn with colour targets that do
    // what the target scale rules and the aspect ratio make of this surface (metal_surfaces.mm target_rules): they
    // read only its size, format, layers, levels and tile mode, which it keeps, and settings fixed at launch, so
    // they are worked out once instead of on every bind of a target (a linear walk of the rules and string
    // lookups of the graphic pack's values: 0.33 ms a frame of the render thread in a town). The fields they
    // were worked out from are kept with them and compared.
    struct TargetRules {
        uint32_t width = 0, height = 0, format = 0, slices = 0, mips = 0, tileMode = 0;
        bool isDepth = false, compressed = false, valid = false;
        uint8_t kind = 0;          // metal_surfaces.mm kRule*
        bool extent = false;       // a Cemu pack's TextureRedefine gives its size (kx, ky)
        bool screen = false;       // follows the internal resolution, not the GamePad: takes the aspect ratio's factors
        float kx = 1.0f, ky = 1.0f;
    };
    mutable TargetRules rules;
    // dynamic resolution (dynres.h): the factor of the internal resolution in `scale` (1: off, or a target
    // that keeps its size), a depth buffer that follows its colour targets' factor (match_depth_scale), and
    // textures of other recent scales kept for the next change (metal_surfaces.mm rescale)
    float dyn = 1.0f;
    bool dynMatched = false;
    struct Kept { id<MTLTexture> tex; float scale, dyn, ax, ay, sx, sy; };
    std::vector<Kept> spares;
    // texture cache
    std::vector<SliceMip> sm;  // [mip * slices + slice]
    std::vector<TexRelation*> relations;
    std::vector<TexView*> views;
    TexView* baseView = nullptr;
    bool reloadFromDynamic = false;  // a related surface was written: sync before use
    bool deleted = false;            // removed from the cache; freed at the end of the frame
    uint64_t lastUseFrame = 0;
    SliceMip* slice_mip(uint32_t slice, uint32_t mip) { return &sm[(size_t)mip * slices + slice]; }
    uint32_t mip_slices(uint32_t mip) const { return dim == 2 /* DIM_3D */ ? std::max(slices >> mip, 1u) : slices; }
};

// A display output: the TV or the GamePad screen, each in its own window.
struct Screen {
    id<MTLTexture> tex = nil;          // last image copied to the scan buffer
    float dyn = 1.0f;                  // dynamic resolution factor of that image (the layout uses tex / dyn)
    std::vector<id<MTLTexture>> scanSpares;  // dynamic resolution: scan textures of other sizes
    CAMetalLayer* layer = nil;
    std::atomic<bool> srgb{false};     // scan buffer is sRGB: the display applies the encoding
    std::atomic<bool> visible{true};   // nextDrawable blocks while the window is covered
};

uint64_t next_write_seq();
Surface* match_depth_scale(Surface* depth, const Surface* color);
// a draw, clear or copy wrote this slice of this level on the GPU (related surfaces sync from it)
void mark_gpu_written(Surface* s, uint32_t slice, uint32_t mip);
// frame boundary: unused / overwritten surfaces are dropped and deleted ones freed (swap)
void texture_cache_frame_end();
extern bool g_repeat_texture_init;  // a lookup created or deleted surfaces: the draw redoes its lookups

struct Renderer {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;

    id<MTLCommandBuffer> cmd = nil;
    id<MTLRenderCommandEncoder> enc = nil;
    bool binding = false;  // a draw is binding its textures to the open encoder (no blits now)
    // attachments of the open render encoder
    Surface* passColor[8] = {};
    uint32_t mainDepthAddr = 0;
    Surface* passDepth = nullptr;
    uint32_t passColorSlice[8] = {}, passDepthSlice = 0;
    uint32_t passColorMip[8] = {}, passDepthMip = 0;

    // guest memory visible to the GPU (no-copy buffers)
    struct GuestRange {
        uint32_t base, size;
        id<MTLBuffer> buf;
    };
    std::vector<GuestRange> guest;

    // outputs
    Screen tv, drc;
    id<MTLRenderPipelineState> presentPipeline = nil;
    id<MTLRenderPipelineState> presentPipelineSRGB = nil;
    id<MTLSamplerState> linearClamp = nil;

    // surfaces keyed by guest address (several may share an address with different shapes)
    std::unordered_multimap<uint32_t, std::unique_ptr<Surface>> surfaces;
    std::vector<Surface*> linearTargets;  // linear-aligned colour surfaces (never removed): GX2DrawDone write-back

    uint64_t frame = 0;
    uint64_t drawCount = 0;
};
extern Renderer R;

// command buffer / encoder management
id<MTLCommandBuffer> command_buffer();
// WWHD_GPU_PASS_TIMES: blit encoders and stray render passes are timed too
id<MTLBlitCommandEncoder> timed_blit_encoder(const char* file, int line);
void time_render_pass(MTLRenderPassDescriptor* rp, const char* file, int line);
#define TIMED_BLIT() timed_blit_encoder(__FILE_NAME__, __LINE__)
void end_encoder();
// main command buffers are numbered: cmd_seq() is the newest (work encoded now goes there)
uint64_t cmd_seq();
bool cmd_seq_done(uint64_t seq);
// readback probes on a second queue (metal_main.mm): probe_begin in a draw before its pass opens,
// probe_commit after it (the probe's command buffer, or nil: it was not kept apart)
bool probe_queue_on();
void probe_begin(id<MTLTexture> target);
id<MTLCommandBuffer> probe_commit();

// Encoding thread (metal_main.mm). The render thread prepares draws and queues their encoder calls
// (q_*); a second thread makes the Metal calls. R.enc and R.cmd belong to the encoding thread while
// work is queued: render-thread code that touches them (command_buffer(), end_encoder(), flush(),
// wait_idle()) waits for the queue to drain first (enc_sync), so blits, uploads, readbacks and
// presentation run as before. Direct mode (WWHD_ENCODE_THREAD=0, F12 captures, pass timing) makes
// every q_* call at once on the render thread. Caught up, the encoding thread sleeps until the render
// thread wakes it (every 32 draws, at commits, when it waits for it: encode_handoff.h).
void enc_sync();
void enc_set_direct(bool direct);  // per draw: captures and pass timing need direct mode
bool enc_pass_open();              // the render thread's view: a render pass is open (queued or real)
struct RasterState {
    uint32_t stencilFront, stencilBack;
    float blend[4];
    uint8_t cull, winding, clip, viewport;  // viewport: set the viewport (draws with attachments)
    float bias[3];                          // depth bias: offset, slope scale, clamp
    MTLViewport vp;
    MTLScissorRect scissor;
};
void q_begin_pass(MTLRenderPassDescriptor* rp);
void q_end_pass();  // ends the open pass; may commit the command buffer (chunked submission)
void q_pipeline(id<MTLRenderPipelineState> p);
void q_depth_state(id<MTLDepthStencilState> d);
void q_raster(const RasterState& r);
void q_texture(bool vertex, id<MTLTexture> t, uint32_t i);
void q_sampler(bool vertex, id<MTLSamplerState> s, uint32_t i);
void q_buffer(bool vertex, id<MTLBuffer> b, NSUInteger off, uint32_t i);
void q_buffer_offset(bool vertex, NSUInteger off, uint32_t i);
void q_bytes(bool vertex, const void* data, uint32_t n, uint32_t i);
void q_draw(MTLPrimitiveType t, uint32_t start, uint32_t count, uint32_t instances);
void q_draw_indexed(MTLPrimitiveType t, uint32_t count, MTLIndexType it, id<MTLBuffer> ib, NSUInteger off, uint32_t instances,
                    int32_t baseVertex, uint32_t baseInstance);
void q_vertex_barrier();  // stream out: buffer writes of the vertex stage visible to later draws
void q_visibility(MTLVisibilityResultMode mode, NSUInteger offset);
void q_command_buffer(void (^block)(id<MTLCommandBuffer>));  // runs on the encoding thread with the current command buffer

// guest memory -> (buffer, offset); returns nil if the address is not GPU-visible
id<MTLBuffer> guest_buffer(uint32_t addr, uint32_t* offset);

// Buffer handling (metal_draw.mm, metal_main.mm): upload chunks shared by the command buffers that fill
// them, and commits batched while the GPU has queued work. Both are on unless a window of the
// WWHD_BUFFER_AB A/B turns them off (render thread).
bool buffers_share();
bool buffers_batch();
// the render thread's per-draw trims (metal_main.mm: WWHD_RT_TRIM=0 off, WWHD_RT_TRIM_AB=1 alternates). Render thread.
bool rt_trim_on();
// programs hashed (metal_draw.mm program_hash), and those a write check found unchanged instead
struct ProgramChecks { uint64_t hashed, unwritten; };
ProgramChecks program_checks();
// WWHD_ALIAS_CENSUS=1: copies between surfaces of one guest address made because a draw binds one as its target
extern uint64_t g_target_sync_copies, g_target_sync_bytes;
void alias_census_report();
void rt_trim_applied(bool on);  // metal_draw.mm: what follows the switch outside metal_main.mm (the profiler)
// shader lookups of each stage ([0] vertex, [1] pixel) since the start (metal_draw.mm get_shader)
struct ShaderLookups { uint64_t fast[2], full[2], same[2]; };
ShaderLookups shader_lookups();
struct PoolRetire;                 // the upload chunks a commit gives back
PoolRetire* pool_take_used();      // render thread, at a commit (nullptr: nothing to give back)
void pool_attach(id<MTLCommandBuffer> cmd, PoolRetire* r);  // given back when cmd completes (nil: now)
void pool_retire(id<MTLCommandBuffer> cmd);                 // both, before cmd commits

// views: what draws sample (SQ_TEX_RESOURCE words) and render to (CB_COLOR* / DB_DEPTH_* registers, or
// GX2ColorBuffer / GX2DepthBuffer structs; numSlices: the view's slice count for clears)
TexView* sampled_texture(const uint32_t* texWords, bool isDepthSampler);
TexView* color_target(const uint32_t* regs, int index);
TexView* depth_target(const uint32_t* regs);
TexView* surface_from_color_buffer(uint32_t gx2ColorBuffer, uint32_t* numSlices = nullptr);
TexView* surface_from_depth_buffer(uint32_t gx2DepthBuffer, uint32_t* numSlices = nullptr);
void upload_surface(Surface* s);

// internal resolution (Graphics menu / R / WWHD_RES_SCALE): render targets are allocated at this
// multiple of their guest size; a change takes effect at the next frame (targets are resized on next use)
float res_scale();          // the factor in effect this frame
void set_res_scale(float f);
void latch_res_scale();     // frame boundary: apply a requested change (resolution and aspect ratio)
// aspect ratio of the TV picture the game is drawing from the next frame on (aspect.cpp via the swap
// command); screen-shaped render targets are made that much wider/taller than their guest size
void set_frame_aspect(float a);
// draws `src` (whole texture, or its top-left uvMax fraction) stretched over `dst`'s rect (pixels; w=0: all)
void resample(id<MTLTexture> src, id<MTLTexture> dst, const FormatInfo& fmt, uint32_t slices, float uMax = 1, float vMax = 1,
              uint32_t dstW = 0, uint32_t dstH = 0);
void forget_texture_views();  // metal_draw.mm: textures were replaced
void forget_texture_views(const std::unordered_set<TexView*>& dying);  // the host views of these (lookaside), else all
// metal_draw.mm render-thread lookasides (WWHD_LOOKASIDE, WWHD_LOOKASIDE_AB): per-stage shader generations,
// last pipeline and depth-stencil state, texture views kept across frees of other surfaces
struct LookasideCounts { uint64_t pipelineHits, depthHits, viewsMade, viewsDropped, viewClears; };
LookasideCounts lookaside_counts();
bool lookaside_on();
void lookaside_set(bool on);

}  // namespace gfx
