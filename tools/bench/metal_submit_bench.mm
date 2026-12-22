// What drives the CPU cost of submitting Metal work (2.5 ms/frame of IOGPUCommandQueueSubmitCommandBuffers in
// BotW town profiles, on Metal's own submission thread). Each case builds "frames" like a BotW frame and reports
// process CPU per frame (all threads, user + system: encoding, Metal's submission thread and the kernel) and how
// much of it is system time. Cases vary one thing at a time: render passes per frame, command buffers per frame,
// distinct textures bound, draws per pass, and a residency set holding the textures.
//
//   clang++ -std=c++17 -O2 -fobjc-arc tools/bench/metal_submit_bench.mm -framework Metal -framework Foundation \
//       -framework QuartzCore -o build/metal_submit_bench && build/metal_submit_bench [FRAMES]
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <sys/resource.h>
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

static const char* kShaders = R"(
#include <metal_stdlib>
using namespace metal;
struct V { float4 pos [[position]]; };
vertex V vs(uint vid [[vertex_id]], constant float4* b [[buffer(0)]]) {
    float2 p = float2((vid << 1) & 2, vid & 2) * 0.01;
    V o; o.pos = float4(p * 2.0 - 1.0 + b[0].xy, 0.5, 1.0); return o;
}
fragment half4 fs(V in [[stage_in]], texture2d<half> t0 [[texture(0)]], texture2d<half> t1 [[texture(1)]],
                  texture2d<half> t2 [[texture(2)]], texture2d<half> t3 [[texture(3)]]) {
    constexpr sampler s;
    float2 uv = in.pos.xy / 64.0;
    return t0.sample(s, uv) + t1.sample(s, uv) + t2.sample(s, uv) + t3.sample(s, uv);
}
)";

struct Case {
    std::string name;
    int passes, cbs, draws, textures;  // per frame; textures = distinct textures bound over the frame
    bool residency = false;
};

static double cpu_s(double* sys) {
    rusage r;
    getrusage(RUSAGE_SELF, &r);
    *sys = r.ru_stime.tv_sec + r.ru_stime.tv_usec / 1e6;
    return *sys + r.ru_utime.tv_sec + r.ru_utime.tv_usec / 1e6;
}

int main(int argc, char** argv) {
    @autoreleasepool {
        const int frames = argc > 1 ? atoi(argv[1]) : 300;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError* err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(kShaders) options:nil error:&err];
        if (!lib) { fprintf(stderr, "%s\n", err.localizedDescription.UTF8String); return 1; }
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        // render targets: a few big ones like the game's (G-buffer size) and many small
        std::vector<id<MTLTexture>> rts;
        for (int i = 0; i < 24; i++) {
            const int w = i < 6 ? 1920 : i < 12 ? 960 : 256, h = w * 9 / 16;
            MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:NO];
            d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            d.storageMode = MTLStorageModePrivate;
            rts.push_back([dev newTextureWithDescriptor:d]);
        }
        // sampled textures: 256x256 with mips, private, like the game's
        std::vector<id<MTLTexture>> tex;
        for (int i = 0; i < 4000; i++) {
            MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:256 height:256 mipmapped:YES];
            d.usage = MTLTextureUsageShaderRead;
            d.storageMode = MTLStorageModePrivate;
            tex.push_back([dev newTextureWithDescriptor:d]);
        }
        id rset = nil;
        if (@available(macOS 15.0, *)) {
            MTLResidencySetDescriptor* rd = [MTLResidencySetDescriptor new];
            rd.initialCapacity = tex.size() + rts.size();
            id<MTLResidencySet> s = [dev newResidencySetWithDescriptor:rd error:&err];
            for (auto& t : tex) [s addAllocation:t];
            for (auto& t : rts) [s addAllocation:t];
            [s commit];
            [s requestResidency];
            rset = s;
        }
        id<MTLBuffer> ubuf = [dev newBufferWithLength:1 << 20 options:MTLResourceStorageModeShared];

        std::vector<Case> cases = {
            {"town-like: 165 passes, 12 cbs, 3300 draws, 1500 tex", 165, 12, 3300, 1500},
            {"same, 1 cb", 165, 1, 3300, 1500},
            {"same, 30 cbs", 165, 30, 3300, 1500},
            {"same, 60 passes", 60, 12, 3300, 1500},
            {"same, 20 passes", 20, 12, 3300, 1500},
            {"same, 300 tex", 165, 12, 3300, 300},
            {"same, 50 tex", 165, 12, 3300, 50},
            {"same, 4000 tex", 165, 12, 3300, 4000},
            {"same, 800 draws", 165, 12, 800, 1500},
            {"town-like + residency set", 165, 12, 3300, 1500, true},
            {"165 passes, 12 cbs, 3300 draws, 50 tex + rset", 165, 12, 3300, 50, true},
        };
        // warm-up (pipeline, first-use residency)
        printf("%-52s %9s %9s %9s\n", "case (median of 3 rounds)", "CPU ms/f", "sys ms/f", "wall ms/f");
        std::vector<std::vector<double>> cpu(cases.size()), sys(cases.size()), wall(cases.size());
        for (int round = -1; round < 3; round++) {
            for (size_t ci = 0; ci < cases.size(); ci++) {
                const Case& c = cases[ci];
                if (@available(macOS 15.0, *)) {
                    if (c.residency) [q addResidencySet:rset];
                }
                double s0, s1;
                const double c0 = cpu_s(&s0);
                const double w0 = CACurrentMediaTime();
                const int nf = round < 0 ? 20 : frames;
                uint32_t texAt = 0;
                id<MTLCommandBuffer> last = nil;
                for (int f = 0; f < nf; f++) @autoreleasepool {
                    const int passesPerCb = (c.passes + c.cbs - 1) / c.cbs;
                    int pass = 0, drawsLeft = c.draws;
                    for (int b = 0; b < c.cbs && pass < c.passes; b++) {
                        id<MTLCommandBuffer> cb = [q commandBuffer];
                        for (int p = 0; p < passesPerCb && pass < c.passes; p++, pass++) {
                            MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
                            rp.colorAttachments[0].texture = rts[pass % rts.size()];
                            rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
                            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                            [e setRenderPipelineState:ps];
                            const int nd = std::max(1, drawsLeft / std::max(1, c.passes - pass));
                            drawsLeft -= nd;
                            for (int d = 0; d < nd; d++) {
                                [e setVertexBuffer:ubuf offset:(d % 4096) * 256 atIndex:0];
                                for (int t = 0; t < 4; t++) [e setFragmentTexture:tex[(texAt++) % c.textures] atIndex:t];
                                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                            }
                            [e endEncoding];
                        }
                        [cb commit];
                        last = cb;
                    }
                    if (f % 2) [last waitUntilCompleted];  // at most ~2 frames in flight, like the game
                }
                [last waitUntilCompleted];
                const double w1 = CACurrentMediaTime();
                const double c1 = cpu_s(&s1);
                if (@available(macOS 15.0, *)) {
                    if (c.residency) [q removeResidencySet:rset];
                }
                if (round >= 0) {
                    cpu[ci].push_back((c1 - c0) * 1000 / nf);
                    sys[ci].push_back((s1 - s0) * 1000 / nf);
                    wall[ci].push_back((w1 - w0) * 1000 / nf);
                }
            }
        }
        auto med = [](std::vector<double> v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
        for (size_t ci = 0; ci < cases.size(); ci++)
            printf("%-52s %9.2f %9.2f %9.2f\n", cases[ci].name.c_str(), med(cpu[ci]), med(sys[ci]), med(wall[ci]));
    }
}
