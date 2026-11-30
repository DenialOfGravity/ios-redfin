// (redfin ui90) HM_HEAP: small buffers and textures are blocks of 2-4 MB slabs, not GEM objects of their own; a block
// is never handed out while a command buffer holds its Buffer; freed blocks merge and are taken again; zeroed where
// a new GEM object would read zero; empty slabs let go by trims; HM_HEAP=0 makes every buffer a GEM object as before.
#include <cstring>
#include <set>

#include "hakios-metal/command.hpp"
#include "hakios-metal/fake_gpu.hpp"
#include "hakios-metal/texture.hpp"
#include "test.hpp"

using namespace hakios::metal;

namespace {
std::shared_ptr<Texture> rt(Gpu& g, uint32_t w, uint32_t h) {
    TextureDesc d;
    d.format = PixelFormat::kBGRA8Unorm;
    d.width = w;
    d.height = h;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    std::string why;
    return Texture::make(g, d, &why);
}
}  // namespace

TEST(heap_classes_round_up_by_at_most_a_quarter) {
    CHECK_EQ(Gpu::heapClass(1), 16384ull);
    CHECK_EQ(Gpu::heapClass(16384), 16384ull);
    CHECK_EQ(Gpu::heapClass(16385), 32768ull);
    CHECK_EQ(Gpu::heapClass(65536), 65536ull);
    CHECK_EQ(Gpu::heapClass(65537), 81920ull);   // 64 KB + 16 KB
    for (uint64_t s = 1; s < (4ull << 20); s = s * 5 / 4 + 777) {
        const uint64_t c = Gpu::heapClass(s);
        CHECK(c >= s);
        CHECK(c % 16384 == 0);
        CHECK(s <= 65536 || c <= s + s / 4 + 16384);
    }
}

TEST(heap_blocks_share_one_slab_and_one_gem_object) {
    Gpu gpu(std::make_unique<FakeGpu>());
    gpu.setHeap(Gpu::HeapConfig{});   // (on, whatever HM_HEAP says)
    std::string why;
    const uint64_t gem0 = gpu.cacheStats().gemNew;
    std::vector<std::shared_ptr<Buffer>> bs;
    std::set<uint32_t> handles;
    for (int i = 0; i < 20; i++) {
        bs.push_back(newBuffer(gpu, 1000 + 3000 * i, &why));
        CHECK(bs.back() != nullptr && bs.back()->heaped());
        handles.insert(bs.back()->bo().handle());
    }
    CHECK_EQ(gpu.cacheStats().gemNew - gem0, 1ull);   // one slab
    CHECK_EQ(handles.size(), size_t(1));
    // the blocks do not overlap and each lies in the slab, its address and mapping one offset in
    for (size_t i = 0; i < bs.size(); i++) {
        const Bo& a = bs[i]->bo();
        CHECK_EQ(a.gpuAddress() - a.baseAddress(), a.offset());
        CHECK(a.offset() + a.size() <= gpu.heapStats().slabBytes);
        for (size_t j = i + 1; j < bs.size(); j++) {
            const Bo& b = bs[j]->bo();
            CHECK(a.gpuAddress() + a.size() <= b.gpuAddress() || b.gpuAddress() + b.size() <= a.gpuAddress());
        }
        // bufferAt finds each by an address inside it
        uint64_t off = 0;
        CHECK(bufferAt(bs[i]->gpuAddress() + 5, &off) == bs[i]);
        CHECK_EQ(off, 5ull);
    }
    CHECK_EQ(gpu.heapStats().blocks, 20ull);
    bs.clear();
    CHECK_EQ(gpu.heapStats().blocks, 0ull);
    CHECK_EQ(gpu.heapStats().usedBytes, 0ull);
    CHECK_EQ(gpu.heapStats().slabs, 1ull);   // empty, kept
}

TEST(heap_freed_blocks_merge_and_are_taken_again) {
    Gpu gpu(std::make_unique<FakeGpu>());
    gpu.setHeap(Gpu::HeapConfig{});   // (on, whatever HM_HEAP says)
    std::string why;
    std::vector<std::shared_ptr<Buffer>> bs;
    for (int i = 0; i < 8; i++) bs.push_back(newBuffer(gpu, 128 << 10, &why));   // 8 x 128 KB: half the slab
    const uint64_t at3 = bs[3]->gpuAddress();
    bs[2].reset(), bs[3].reset(), bs[4].reset();   // three neighbours: one free range of 384 KB
    std::shared_ptr<Buffer> big = newBuffer(gpu, 300 << 10, &why);   // a 320 KB class: best fit is the merged hole? no --
    CHECK(big != nullptr && big->heaped());
    // the best fit is the smallest range that holds it: the 384 KB hole (the tail is ~1 MB)
    CHECK_EQ(big->gpuAddress(), at3 - (128 << 10));
    CHECK_EQ(gpu.heapStats().slabs, 1ull);
    // a block freed then asked for again (same class) is the same memory: not zeroed for a texture, zeroed for a buffer
    std::shared_ptr<Buffer> b = newBuffer(gpu, 64 << 10, &why);
    const uint64_t a = b->gpuAddress();
    memset(b->contents(), 0xab, 64 << 10);
    b.reset();
    std::shared_ptr<Buffer> c = newBuffer(gpu, 64 << 10, &why);
    CHECK_EQ(c->gpuAddress(), a);
    CHECK(c->reused());
    const uint8_t* p = static_cast<const uint8_t*>(c->contents());
    bool zero = true;
    for (size_t i = 0; i < (64 << 10); i++) zero = zero && p[i] == 0;
    CHECK(zero);
}

TEST(heap_never_hands_out_a_block_in_flight) {
    Gpu gpu(std::make_unique<FakeGpu>());
    gpu.setHeap(Gpu::HeapConfig{});   // (on, whatever HM_HEAP says)
    std::string why;
    std::shared_ptr<CommandQueue> q = CommandQueue::make(gpu, &why);
    CHECK(q != nullptr);
    std::shared_ptr<Texture> t = rt(gpu, 64, 64);
    CHECK(t != nullptr && t->buffer()->heaped());
    const uint64_t at = t->buffer()->gpuAddress();
    auto cb = q->commandBuffer();
    RenderPass p;
    p.color0 = t.get();
    p.load = LoadAction::kClear;
    CHECK(cb->clear(p, render::Options{}));
    cb->commit();
    t.reset();   // the command buffer still holds it
    std::shared_ptr<Texture> u = rt(gpu, 64, 64);
    CHECK(u->buffer()->gpuAddress() != at);
    cb->waitUntilCompleted();
    cb.reset();
    std::shared_ptr<Texture> v = rt(gpu, 64, 64);
    CHECK_EQ(v->buffer()->gpuAddress(), at);   // now free: taken again
}

TEST(heap_big_ones_and_off_are_gem_objects_of_their_own) {
    Gpu gpu(std::make_unique<FakeGpu>());
    gpu.setHeap(Gpu::HeapConfig{});   // (on, whatever HM_HEAP says)
    std::string why;
    std::shared_ptr<Buffer> big = newBuffer(gpu, 2 << 20, &why);
    CHECK(big != nullptr && !big->heaped());
    Gpu::HeapConfig off;
    off.on = false;
    gpu.setHeap(off);
    const uint64_t gem0 = gpu.cacheStats().gemNew;
    std::shared_ptr<Buffer> a = newBuffer(gpu, 4096, &why), b = newBuffer(gpu, 4096, &why);
    CHECK(!a->heaped() && !b->heaped());
    CHECK_EQ(gpu.cacheStats().gemNew - gem0, 2ull);
    CHECK_EQ(gpu.heapStats().slabs, 0ull);
}

TEST(heap_empty_slabs_go_on_trims) {
    Gpu gpu(std::make_unique<FakeGpu>());
    gpu.setHeap(Gpu::HeapConfig{});   // (on, whatever HM_HEAP says)
    std::string why;
    std::vector<std::shared_ptr<Buffer>> bs;
    for (int i = 0; i < 6; i++) bs.push_back(newBuffer(gpu, 1 << 20, &why));   // 1 MB blocks in 4 MB slabs: two slabs
    CHECK_EQ(gpu.heapStats().slabs, 2ull);
    bs.clear();
    CHECK_EQ(gpu.heapStats().slabs, 2ull);   // two empty ones kept until a trim
    CHECK_EQ(gpu.heapTrim(false), 4ull << 20);   // an idle trim keeps HM_HEAP_KEEP (1)
    CHECK_EQ(gpu.heapStats().slabs, 1ull);
    CHECK_EQ(gpu.heapTrim(true), 4ull << 20);
    CHECK_EQ(gpu.heapStats().slabs, 0ull);
    // a slab with a live block is never let go
    std::shared_ptr<Buffer> live = newBuffer(gpu, 4096, &why);
    CHECK_EQ(gpu.heapTrim(true), 0ull);
    CHECK_EQ(gpu.heapStats().slabs, 1ull);
}
