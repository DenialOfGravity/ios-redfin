// (redfin hm-perf) drawbench: the CPU of CommandBuffer::draw on a CoreAnimation-shaped frame, on the fake GPU, with the
// switches backboardd runs (set them in the environment: HM_CULL=2 HM_DEADFILL=2 HM_NOUC=1 HM_DRAW_SKIP=all ...).
// Not a test (no checks beyond "drawn"): `make drawbench` then
//   out/host/drawbench [--chip a620] [FRAMES]        ns a draw (best of 5 runs), words a draw, draws culled/dropped
// A frame: one full-screen pass of 30 draws (an opaque full-screen fill, then quads of fixed_vert_lph_spc -- each its own
// six vertices in a setVertexBytes-like buffer with a cacheable shadow, the transform at buffer 1 -- blended and opaque,
// every fourth a textured draw, its texture changing), then two small passes of 3 draws each. As the phone trace: ~30
// draws a full-screen pass.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/command.hpp"
#include "hakios-metal/fake_gpu.hpp"
#include "hakios-metal/render.hpp"
#include "hakios-metal/texture.hpp"
#include "../tests/fixtures/tri_attr_vs_air.hpp"
#include "../tests/fixtures/tri_color_fs_air.hpp"
#include "../tests/fixtures/tri_color_vs_air.hpp"
#include "../tests/fixtures/tri_tex_fs_air.hpp"

using namespace hakios::metal;
namespace kernels = hakios::metal::kernels;

namespace {
double nowNs() {
    return double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
std::shared_ptr<Texture> tex(Gpu& g, uint32_t w, uint32_t h, uint32_t usage) {
    TextureDesc d;
    d.format = PixelFormat::kBGRA8Unorm;
    d.width = w;
    d.height = h;
    d.usage = usage;
    std::string why;
    auto t = Texture::make(g, d, &why);
    if (t == nullptr) {
        std::fprintf(stderr, "texture: %s\n", why.c_str());
        exit(1);
    }
    return t;
}
struct Bench {
    std::unique_ptr<Gpu> gpu;
    std::unique_ptr<CommandQueue> queue;
    std::shared_ptr<Texture> screen, small[2], img[4];
    std::shared_ptr<Buffer> vb, ub;
    Sampler smp;
    Program blended, opaque, textured;
    const uint32_t W = 1125, H = 2436;
    uint32_t quad = 0;
    Bench() {
        gpu = std::make_unique<Gpu>(std::make_unique<FakeGpu>());
        std::string why;
        queue = CommandQueue::make(*gpu, &why);
        screen = tex(*gpu, W, H, kTextureUsageRenderTarget | kTextureUsageRead);
        for (auto& s : small) s = tex(*gpu, 64, 64, kTextureUsageRenderTarget | kTextureUsageRead);
        for (auto& t : img) t = tex(*gpu, 128, 128, kTextureUsageRead);
        makeSampler(SamplerDesc{}, &smp, &why);
        vb = newBuffer(*gpu, 4096 * 72, &why);
        ub = newBuffer(*gpu, 256, &why);
        const float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        memcpy(ub->contents(), m, 64);
        ub->setShadow(m, 64);
        std::vector<uint8_t> all(vb->length());
        for (uint32_t q = 0; q < 4096; q++) {
            float x0 = -1 + 2.0f * float(q % 9) / 9, y0 = -1 + 2.0f * float((q / 9) % 17) / 17, x1 = x0 + 0.2f, y1 = y0 + 0.1f;
            if (q % 64 == 0) x0 = -1, y0 = -1, x1 = 1, y1 = 1;   // (a full-screen one now and then)
            const float xy[6][2] = {{x0, y0}, {x1, y0}, {x0, y1}, {x1, y0}, {x1, y1}, {x0, y1}};
            const uint32_t colour = 0xff000000u | (q * 2654435761u >> 8);
            for (int i = 0; i < 6; i++) {
                memcpy(&all[(q * 6 + i) * 12], xy[i], 8);
                memcpy(&all[(q * 6 + i) * 12 + 8], &colour, 4);
            }
        }
        memcpy(vb->contents(), all.data(), all.size());
        vb->setShadow(all.data(), all.size());
        blended = Program{kernels::tri_attr_vs_air, kernels::tri_color_fs_air, Linkage{}, "fixed_vert_lph_spc+blend"};
        blended.vs.k.name = "fixed_vert_lph_spc";
        blended.vertexDescriptor.attributes[0] = VertexAttribute{VertexFormat::kFloat2, 0, 0};
        blended.vertexDescriptor.attributes[1] = VertexAttribute{VertexFormat::kUChar4Normalized, 8, 0};
        blended.vertexDescriptor.layouts[0] = VertexLayout{12, VertexStep::kPerVertex, 1};
        blended.blend.enabled = true;
        blended.blend.srcRgb = blended.blend.srcAlpha = 1;
        blended.blend.dstRgb = blended.blend.dstAlpha = 5;
        opaque = blended;
        opaque.name = "fixed_vert_lph_spc+opaque";
        opaque.blend.enabled = false;
        textured = Program{kernels::tri_color_vs_air, kernels::tri_tex_fs_air, Linkage{}, "tex"};
        textured.blend = blended.blend;
    }
    // sysmem, as backboardd's passes (HM_GMEM=0; =auto keeps light ones in sysmem too). DRAWBENCH_GMEM=1: GMEM allowed
    static render::Options opts() {
        render::Options o;
        o.gmem = getenv("DRAWBENCH_GMEM") != nullptr && atoi(getenv("DRAWBENCH_GMEM")) != 0;
        return o;
    }
    bool quadDraw(CommandBuffer& cb, const Program& p, const RenderPass& pass, uint32_t w, uint32_t h, uint32_t q) {
        Draw d;
        d.viewport = Viewport{0, 0, double(w), double(h), 0, 1};
        d.vertexCount = 6;
        Bindings vs;
        vs.buffers = {Binding{vb.get(), uint64_t(q % 4096) * 72}, Binding{ub.get(), 0}};
        return cb.draw(p, pass, d, vs, Bindings{}, opts());
    }
    bool texDraw(CommandBuffer& cb, const RenderPass& pass, uint32_t w, uint32_t h, uint32_t i) {
        Draw d;
        d.viewport = Viewport{0, 0, double(w), double(h), 0, 1};
        d.vertexCount = 3;
        Bindings fs;
        fs.textures = {img[(i / 4) % 4].get()};
        fs.samplers = {&smp};
        return cb.draw(textured, pass, d, Bindings{}, fs, opts());
    }
    // one frame; the draws it made
    uint32_t frame(CommandBuffer& cb) {
        uint32_t n = 0;
        RenderPass full;
        full.color0 = screen.get();
        full.load = LoadAction::kLoad;
        bool ok = true;
        // the full-screen pass: an opaque fill over all, then 29 draws
        ok = ok && quadDraw(cb, opaque, full, W, H, 0), n++;
        for (uint32_t i = 1; i < 30; i++, n++) {
            if (i % 4 == 3) ok = ok && texDraw(cb, full, W, H, i);
            else ok = ok && quadDraw(cb, i % 5 == 0 ? opaque : blended, full, W, H, ++quad);
        }
        for (auto& s : small) {
            RenderPass p;
            p.color0 = s.get();
            p.load = LoadAction::kClear;
            for (uint32_t i = 0; i < 3; i++, n++) ok = ok && quadDraw(cb, blended, p, 64, 64, ++quad);
        }
        if (!ok) {
            std::fprintf(stderr, "a draw was refused: %s\n", cb.error().c_str());
            exit(1);
        }
        return n;
    }
};
}  // namespace

int main(int argc, char** argv) {
    const char* chip = "a620";
    if (argc > 2 && strcmp(argv[1], "--chip") == 0) {
        chip = argv[2];
        argv += 2, argc -= 2;
    }
    FakeGpu::defaultChip() = strcmp(chip, "a635") == 0 ? &a6xx::kChipA635 : &a6xx::kChipA620;
    a6xx::selectChip(*FakeGpu::defaultChip());
    const uint32_t frames = argc > 1 ? uint32_t(atoi(argv[1])) : 200;
    const int runs = getenv("DRAWBENCH_RUNS") ? atoi(getenv("DRAWBENCH_RUNS")) : 5;
    const bool commit = getenv("DRAWBENCH_COMMIT") == nullptr || atoi(getenv("DRAWBENCH_COMMIT")) != 0;
    Bench b;
    double best = 1e30;
    uint64_t draws = 0, words = 0;
    // (redfin hm-perf) DRAWBENCH_HASH=1: an FNV-1a hash of every frame's words (the switches' byte identity on this frame)
    const bool hash = getenv("DRAWBENCH_HASH") != nullptr && atoi(getenv("DRAWBENCH_HASH")) != 0;
    uint64_t h = 1469598103934665603ull;
    for (int r = 0; r < runs; r++) {
        double ns = 0;
        draws = words = 0;
        for (uint32_t f = 0; f < frames; f++) {
            auto cb = b.queue->commandBuffer();
            const double t0 = nowNs();
            draws += b.frame(*cb);
            ns += nowNs() - t0;
            words += cb->streamWords();
            if (hash && r == 0) {
                for (uint32_t w : cb->streamForTesting()) h = (h ^ w) * 1099511628211ull;
            }
            if (commit) {
                cb->commit();
                cb->waitUntilCompleted();
            }
        }
        best = std::min(best, ns / double(draws));
    }
    std::printf("drawbench: %s, %u frames x %llu draws: %.0f ns/draw (best of %d), %.1f words/draw\n", chip, frames,
                (unsigned long long)(draws / frames), best, runs, double(words) / double(draws));
    if (hash) std::printf("drawbench: words hash %016llx\n", (unsigned long long)h);
    // (redfin ui90) HM_HEAP: what a frame's transient objects cost to make and let go -- six render targets of CA's
    // layer sizes and eight setBytes-sized buffers a frame, the textures drawn into once (so that a command buffer holds
    // them until its fence), all let go after it. ns an object (making it alone), GEM objects made a frame
    if (getenv("DRAWBENCH_ALLOC") == nullptr || atoi(getenv("DRAWBENCH_ALLOC")) != 0) {
        static const uint32_t rt[6][2] = {{64, 64}, {128, 128}, {180, 180}, {256, 128}, {320, 320}, {512, 256}};
        static const uint64_t bufs[8] = {256, 512, 1024, 4096, 8192, 16384, 32768, 65536};
        double bestA = 1e30;
        uint64_t gem0 = b.gpu->cacheStats().gemNew, objects = 0;
        for (int r = 0; r < runs; r++) {
            double ns = 0;
            uint64_t made = 0;
            for (uint32_t f = 0; f < frames; f++) {
                std::vector<std::shared_ptr<Texture>> ts;
                std::vector<std::shared_ptr<Buffer>> bs;
                auto cb = b.queue->commandBuffer();
                std::string why;
                const double t0 = nowNs();
                for (auto& s : rt) ts.push_back(tex(*b.gpu, s[0], s[1], kTextureUsageRenderTarget | kTextureUsageRead));
                for (uint64_t n : bufs) bs.push_back(newBuffer(*b.gpu, n, &why));
                ns += nowNs() - t0;
                made += 14;
                for (auto& t : ts) {
                    RenderPass p;
                    p.color0 = t.get();
                    p.load = LoadAction::kClear;
                    b.quadDraw(*cb, b.blended, p, t->width(), t->height(), ++b.quad);
                }
                cb->commit();
                cb->waitUntilCompleted();
            }
            objects = made;
            bestA = std::min(bestA, ns / double(made));
        }
        const Gpu::HeapStats hs = b.gpu->heapStats();
        std::printf("alloc: %.0f ns an object (best of %d), %.2f GEM objects made a frame (%llu objects a run); heap %llu slabs %llu KB, %llu blocks live\n",
                    bestA, runs, double(b.gpu->cacheStats().gemNew - gem0) / double(frames) / runs, (unsigned long long)objects,
                    (unsigned long long)hs.slabs, (unsigned long long)(hs.slabBytes >> 10), (unsigned long long)hs.blocks);
    }
    return 0;
}
