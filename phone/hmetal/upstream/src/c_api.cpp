// Queue, command buffer, deferred encoder, program, and render C API (GPU-38).
// SPDX-License-Identifier: MIT
#include "c_api_internal.hpp"

namespace {
// Deferred recording (hakios_metal_queue_set_deferred): what a command buffer is told to record is done by one thread
// of the queue's own, in the order it was told, while the caller goes on -- CoreAnimation's render thread then spends
// on a draw only the copy of its arguments, and the encoding (some 40 us a draw on the phone, 2 November) runs on
// another core beside its next work. One thread for all of a queue's command buffers: CommandQueue's pools are not made
// for two recorders at once, and commits stay in order. What the caller asks back waits for that buffer's work first.
//
// (redfin ws-hm-defer) the thread is named (hakios_metal_queue_set_deferred2; default "hakios.metal.defer"), takes the
// scheduling of the thread that posts to it (pthread policy and priority, and on Darwin the QoS class: CoreAnimation's
// render thread is fixed priority 54), read at the first post and at each commit; a command buffer's tally (jobs, the
// thread's time on them, the queue's depth when its commit was posted) and the process's (hakios_metal_defer_counts:
// busy time, jobs, the caller's waits for the thread) are kept for HM_PROF / HM_TRACE. The tally is shared with the
// jobs, so a command buffer freed on the thread itself (its callback, run there when its commit is refused) leaves
// nothing the thread touches after; the thread's own state is shared with it, so the last reference to a Deferrer let
// go on its own thread detaches it instead of joining itself.
std::atomic<uint64_t> gDeferBusyNs{0}, gDeferJobs{0}, gDeferWaits{0}, gDeferWaitNs{0}, gDeferPosts{0}, gDeferMaxDepth{0};
int64_t deferNowNs() {
    return int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
// the scheduling a posting thread runs with, for the deferred thread to take
struct Sched {
    int policy = -1, priority = 0, qos = 0;
    bool operator==(const Sched& o) const { return policy == o.policy && priority == o.priority && qos == o.qos; }
};
Sched schedOfThisThread() {
    Sched s;
    sched_param p{};
    if (pthread_getschedparam(pthread_self(), &s.policy, &p) != 0) return Sched{};
    s.priority = p.sched_priority;
#ifdef __APPLE__
    qos_class_t q = QOS_CLASS_UNSPECIFIED;
    int rel = 0;
    if (pthread_get_qos_class_np(pthread_self(), &q, &rel) == 0) s.qos = int(q);
#endif
    return s;
}
// (GPU-31 Part 3) HM_DEFER_OPT=1 (default; 0: legacy per-job defer): elide empty set_vertex_textures + initial CB
// config-setter posts, inline fast-path Job dispatch, coalesce deferNowNs() per tally slice, defer DrawPost teardown
// until after commit submits, and spin briefly mid-frame (HM_DEFER_SPIN_US, default 150) while a CB is actively encoding
// so the defer thread avoids sleep/wakeup storms and A55 core migrations between consecutive draws.
std::atomic<int> gDeferOptSet{-1};
bool deferOptOn() {
    int v = gDeferOptSet.load(std::memory_order_relaxed);
    if (v < 0) {
        const char* e = getenv("HM_DEFER_OPT");
        v = e == nullptr || e[0] == 0 || atoi(e) != 0;
        gDeferOptSet.store(v, std::memory_order_relaxed);
    }
    return v != 0;
}
int64_t deferSpinNs() {
    if (!deferOptOn()) return 0;
    static const int64_t ns = [] {
        const char* e = getenv("HM_DEFER_SPIN_US");
        if (e == nullptr || e[0] == 0) return int64_t(150) * 1000;
        const long v = strtol(e, nullptr, 10);
        return v > 0 ? int64_t(v) * 1000 : int64_t(0);
    }();
    return ns;
}
inline void cpuYield() {
#if defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    asm volatile("pause" ::: "memory");
#else
    std::this_thread::yield();
#endif
}
struct DrawPost;
void runDeferredDraw(uint8_t kind, hakios_metal_cb* cb, DrawPost* j);
void runDeferredEncoderEnd(hakios_metal_cb* cb);
void runDeferredCommit(hakios_metal_cb* cb, void (*callback)(hakios_metal_cb*, void*), void* context);
void recycleDeferredDraws(std::vector<DrawPost*>& v);
void recycleDeferredDrawNow(DrawPost* j);

}  // namespace

class Deferrer {
public:
    enum JobKind : uint8_t { kFunc = 0, kDraw2 = 1, kDraw3 = 2, kDrawIdx = 3, kEncoderEnd = 4, kCommit = 5 };
    explicit Deferrer(const char* name = nullptr) : st_(std::make_shared<State>()) {
        st_->name = name != nullptr && name[0] != '\0' ? name : "hakios.metal.defer";
        st_->q.reserve(512);
        std::shared_ptr<State> st = st_;
        thread_ = std::thread([st] { run(st); });
    }
    ~Deferrer() {
        {
            std::lock_guard<std::mutex> g(st_->m);
            st_->quit = true;
        }
        st_->more.notify_all();
        if (thread_.get_id() == std::this_thread::get_id()) thread_.detach();   // let go on its own thread: it ends by itself
        else thread_.join();
    }
    void cbBegin() { st_->activeCbs.fetch_add(1, std::memory_order_relaxed); }
    void cbEnd() { st_->activeCbs.fetch_sub(1, std::memory_order_relaxed); }
    void post(const std::shared_ptr<DeferTally>& t, std::function<void()> f, bool commit = false) {
        Job j;
        j.kind = kFunc;
        j.t = t;
        j.f = std::move(f);
        enqueue(std::move(j), commit);
    }
    void postDraw(const std::shared_ptr<DeferTally>& t, JobKind kind, hakios_metal_cb* cb, DrawPost* draw) {
        Job j;
        j.kind = kind;
        j.t = t;
        j.cb = cb;
        j.draw = draw;
        enqueue(std::move(j), false);
    }
    void postEncoderEnd(const std::shared_ptr<DeferTally>& t, hakios_metal_cb* cb) {
        Job j;
        j.kind = kEncoderEnd;
        j.t = t;
        j.cb = cb;
        enqueue(std::move(j), false);
    }
    void postCommit(const std::shared_ptr<DeferTally>& t, hakios_metal_cb* cb, void (*callback)(hakios_metal_cb*, void*), void* context) {
        Job j;
        j.kind = kCommit;
        j.t = t;
        j.cb = cb;
        j.callback = callback;
        j.context = context;
        enqueue(std::move(j), true);
    }
    // until the jobs posted for one command buffer are done
    void drain(const std::shared_ptr<DeferTally>& t) {
        if (t->pending.load() == 0 || inWorker()) return;
        const int64_t t0 = deferNowNs();
        std::unique_lock<std::mutex> g(st_->m);
        st_->done.wait(g, [&] { return t->pending.load() == 0; });
        g.unlock();
        gDeferWaits.fetch_add(1, std::memory_order_relaxed);
        gDeferWaitNs.fetch_add(uint64_t(deferNowNs() - t0), std::memory_order_relaxed);
    }
    // until every job is done (before the caller records something itself)
    void drainAll() {
        if (inWorker()) return;
        std::unique_lock<std::mutex> g(st_->m);
        if (st_->q.empty() && !st_->busy) return;
        const int64_t t0 = deferNowNs();
        st_->done.wait(g, [&] { return st_->q.empty() && !st_->busy; });
        g.unlock();
        gDeferWaits.fetch_add(1, std::memory_order_relaxed);
        gDeferWaitNs.fetch_add(uint64_t(deferNowNs() - t0), std::memory_order_relaxed);
    }
    static bool inWorker() { return worker_; }
    // the thread's name, and the scheduling it asked for last (APPLIED: 1 taken, 0 not yet, -1 refused)
    void describe(char* name, size_t size, int* policy, int* priority, int* qos, int* applied) const {
        if (name != nullptr && size != 0) snprintf(name, size, "%s", st_->name.c_str());
        std::lock_guard<std::mutex> g(st_->m);
        if (policy) *policy = st_->want.policy;
        if (priority) *priority = st_->want.priority;
        if (qos) *qos = st_->want.qos;
        if (applied) *applied = st_->applied;
    }
private:
    struct Job {
        JobKind kind = kFunc;
        std::shared_ptr<DeferTally> t;
        hakios_metal_cb* cb = nullptr;
        DrawPost* draw = nullptr;
        void (*callback)(hakios_metal_cb*, void*) = nullptr;
        void* context = nullptr;
        std::function<void()> f;
    };
    struct State {
        std::mutex m;
        std::condition_variable more, done;
        std::vector<Job> q;
        std::atomic<uint32_t> qCount{0};
        std::atomic<int> activeCbs{0};
        bool busy = false, waiting = false, quit = false;
        std::string name;
        Sched want, have;
        std::atomic<bool> schedSeen{false};
        bool schedChanged = false;
        int applied = 0;
    };
    void enqueue(Job&& job, bool commit) {
        DeferTally* tp = job.t.get();
        tp->pending.fetch_add(1);
        tp->jobs.fetch_add(1, std::memory_order_relaxed);
        gDeferPosts.fetch_add(1, std::memory_order_relaxed);
        if (commit || !st_->schedSeen.load(std::memory_order_relaxed)) follow();
        size_t depth;
        bool needWake;
        {
            std::lock_guard<std::mutex> g(st_->m);
            const bool wasEmpty = st_->q.empty();
            st_->q.push_back(std::move(job));
            st_->qCount.store(uint32_t(st_->q.size()), std::memory_order_release);
            depth = st_->q.size() + (st_->busy ? 1 : 0);
            needWake = deferOptOn() ? st_->waiting : wasEmpty;
        }
        if (commit) tp->depthAtCommit.store(uint32_t(depth), std::memory_order_relaxed);
        uint64_t seen = gDeferMaxDepth.load(std::memory_order_relaxed);
        while (depth > seen && !gDeferMaxDepth.compare_exchange_weak(seen, depth)) {}
        if (needWake) st_->more.notify_one();
    }
    // the poster's scheduling, for the thread to take before its next job
    void follow() {
        const Sched s = schedOfThisThread();
        if (s.policy < 0) return;
        st_->schedSeen.store(true, std::memory_order_relaxed);
        std::lock_guard<std::mutex> g(st_->m);
        if (!(s == st_->want)) {
            st_->want = s;
            st_->schedChanged = true;
        }
    }
    static void apply(State& st, const Sched& s) {
        int ok = 1;
#ifdef __APPLE__
        if (s.qos != 0 && s.qos != int(QOS_CLASS_UNSPECIFIED) && pthread_set_qos_class_self_np(qos_class_t(s.qos), 0) != 0) ok = -1;
#endif
        sched_param p{};
        p.sched_priority = s.priority;
        if (pthread_setschedparam(pthread_self(), s.policy, &p) != 0) ok = -1;
        st.have = s;
        st.applied = ok;
    }
    static void run(std::shared_ptr<State> sp) {
        State& st = *sp;
        worker_ = true;
#ifdef __APPLE__
        pthread_setname_np(st.name.c_str());
#elif defined(__linux__)
        pthread_setname_np(pthread_self(), st.name.substr(0, 15).c_str());   // (Linux: 15 bytes at most)
#endif
        std::vector<Job> batch;
        batch.reserve(512);
        std::vector<DrawPost*> deferRecycle;
        deferRecycle.reserve(512);
        std::unique_lock<std::mutex> g(st.m);
        for (;;) {
            if (st.q.empty() && !st.quit) {
                // Flush deferred DrawPost teardown while idle (or before spinning) so drain() sees all refs dropped.
                if (!deferRecycle.empty()) {
                    st.busy = true;
                    g.unlock();
                    recycleDeferredDraws(deferRecycle);
                    g.lock();
                    st.busy = false;
                    st.done.notify_all();
                    if (!st.q.empty()) goto have_work;
                    if (st.quit) return;
                }
                const int64_t spinBudget = deferSpinNs();
                if (spinBudget > 0 && st.activeCbs.load(std::memory_order_relaxed) > 0) {
                    g.unlock();
                    const int64_t spinStart = deferNowNs();
                    while (st.qCount.load(std::memory_order_acquire) == 0 && !st.quit &&
                           st.activeCbs.load(std::memory_order_relaxed) > 0) {
                        for (int k = 0; k < 16; k++) cpuYield();
                        if (deferNowNs() - spinStart >= spinBudget) break;
                    }
                    if (prof::on()) prof::add(prof::kDeferSpin, uint64_t(deferNowNs() - spinStart));
                    g.lock();
                }
                if (st.q.empty() && !st.quit) {
                    st.waiting = true;
                    st.more.wait(g, [&] { return st.quit || !st.q.empty(); });
                    st.waiting = false;
                }
            }
            if (st.q.empty()) {
                if (!deferRecycle.empty()) {
                    g.unlock();
                    recycleDeferredDraws(deferRecycle);
                    g.lock();
                }
                return;
            }
        have_work:
            if (st.schedChanged) {
                st.schedChanged = false;
                apply(st, st.want);
            }
            batch.swap(st.q);
            st.qCount.store(0, std::memory_order_relaxed);
            st.busy = true;
            g.unlock();
            const bool opt = deferOptOn();
            uint64_t batchNs = 0;
            uint64_t batchJobs = 0;
            DeferTally* sliceTally = nullptr;
            int64_t sliceStart = 0;
            auto flushSlice = [&] {
                if (sliceTally != nullptr) {
                    const int64_t d = deferNowNs() - sliceStart;
                    sliceTally->workNs.fetch_add(d, std::memory_order_relaxed);
                    batchNs += uint64_t(d);
                    sliceTally = nullptr;
                }
            };
            for (Job& j : batch) {
                DeferTally* cur = j.t.get();
                int64_t t0 = 0;
                if (opt) {
                    if (cur != sliceTally) {
                        flushSlice();
                        sliceTally = cur;
                        sliceStart = deferNowNs();
                    }
                } else {
                    t0 = deferNowNs();
                }
                const JobKind kind = j.kind;
                switch (kind) {
                case kFunc:
                    j.f();
                    break;
                case kDraw2:
                case kDraw3:
                case kDrawIdx:
                    runDeferredDraw(uint8_t(kind), j.cb, j.draw);
                    if (opt) {
                        deferRecycle.push_back(j.draw);
                        j.draw = nullptr;
                    } else {
                        recycleDeferredDrawNow(j.draw);
                        j.draw = nullptr;
                    }
                    break;
                case kEncoderEnd:
                    runDeferredEncoderEnd(j.cb);
                    break;
                case kCommit:
                    runDeferredCommit(j.cb, j.callback, j.context);
                    break;
                }
                if (opt && kind == kCommit) {
                    // Record commit time and complete tally before releasing DrawPosts (GPU is already running!).
                    flushSlice();
                }
                std::shared_ptr<DeferTally> t = std::move(j.t);
                j.f = nullptr;
                if (!opt) {
                    const int64_t d = deferNowNs() - t0;
                    t->workNs.fetch_add(d, std::memory_order_relaxed);
                    batchNs += uint64_t(d);
                }
                t->pending.fetch_sub(1, std::memory_order_release);
                batchJobs++;
                if (opt && (kind == kCommit || deferRecycle.size() >= 1024)) {
                    if (!deferRecycle.empty()) recycleDeferredDraws(deferRecycle);
                }
            }
            if (opt) flushSlice();
            batch.clear();
            gDeferBusyNs.fetch_add(batchNs, std::memory_order_relaxed);
            gDeferJobs.fetch_add(batchJobs, std::memory_order_relaxed);
            g.lock();
            if (st.q.empty() && !deferRecycle.empty()) {
                g.unlock();
                recycleDeferredDraws(deferRecycle);
                g.lock();
            }
            st.busy = false;
            st.done.notify_all();
        }
    }
    std::shared_ptr<State> st_;
    static thread_local bool worker_;
    std::thread thread_;   // last: started once the members above exist
};
thread_local bool Deferrer::worker_ = false;

namespace {
inline const std::shared_ptr<Buffer>& fastBufRef(hakios_metal_buffer* b, std::shared_ptr<Buffer>& tmp) {
    static const std::shared_ptr<Buffer> kNull;
    if (b == nullptr) return kNull;
    if (__builtin_expect(b->purge == nullptr, 1)) return b->buffer;
    tmp = liveBuf(b);
    return tmp;
}
inline const std::shared_ptr<Texture>& fastTexRef(hakios_metal_texture* t, std::shared_ptr<Texture>& tmp) {
    static const std::shared_ptr<Texture> kNull;
    if (t == nullptr) return kNull;
    if (__builtin_expect(t->purge == nullptr, 1)) return t->texture;
    if (!t->canPurge && __builtin_expect(t->purge->materialized.load(std::memory_order_acquire), 1)) return t->texture;
    tmp = liveTex(t);
    return tmp;
}
inline void markPosted(hakios_metal_cb* cb, bool commit = false) {
    cb->anyPosted = true;
    if (commit) {
        if (cb->cbActive) {
            cb->cbActive = false;
            cb->deferrer->cbEnd();
        }
    } else if (!cb->cbActive) {
        cb->cbActive = true;
        cb->deferrer->cbBegin();
    }
}
inline hakios_metal_buffer snapshotBuf(hakios_metal_buffer* b) {
    hakios_metal_buffer c;
    c.buffer = liveBuf(b);
    if (b != nullptr) c.length = b->length;
    return c;
}
inline hakios_metal_texture snapshotTex(hakios_metal_texture* t) {
    hakios_metal_texture c;
    c.texture = liveTex(t);
    if (t != nullptr) {
        c.desc = t->desc;
        c.allocBytes = t->allocBytes;
        c.bytesPerRow = t->bytesPerRow;
        c.resId = t->resId;
        c.bpp = t->bpp;
        c.origin = t->origin;
    }
    return c;
}
}  // namespace

namespace {
// deferred recording: whether this call is to be posted rather than done here, and copies of what it names that outlive
// the caller's (the handles are a shared_ptr each: a copy keeps the object alive whatever the caller frees meanwhile)
bool deferring(hakios_metal_cb* cb) { return cb->deferrer != nullptr && !Deferrer::inWorker(); }
// (ws-hm-plugcpu) HM_PLUG_FAST=1: a draw through the C interface with no heap allocation of its own once warm (its
// binding tables reused, each object kept once a command buffer: CommandBuffer::keepOnce); 0 (default) as before.
// The same words either way (c_api_test plugfast_*). Read once; the tests set it with cApiPlugFastForTesting.
std::atomic<int> plugFastSet{-1};
bool plugFast() {
    int v = plugFastSet.load(std::memory_order_relaxed);
    if (v < 0) {
        const char* e = getenv("HM_PLUG_FAST");
#ifdef __APPLE__
        v = e == nullptr || e[0] == '\0' || e[0] != '0';
#else
        v = e != nullptr && e[0] == '1';
#endif
        plugFastSet.store(v, std::memory_order_relaxed);
    }
    return v != 0;
}
void syncAll(hakios_metal_cb* cb) { if (cb->deferrer != nullptr) cb->deferrer->drainAll(); }
void syncOne(hakios_metal_cb* cb) { if (cb->deferrer != nullptr) cb->deferrer->drain(cb->pending); }
template <class H>
struct Handles {
    std::vector<H> copies;
    std::vector<H*> ptrs;
    bool given = false;
    void take(H* const* a, unsigned n) {
        given = a != nullptr;
        copies.resize(n);
        ptrs.assign(n, nullptr);
        for (unsigned i = 0; a != nullptr && i < n; i++) {
            if (a[i] != nullptr) {
                if constexpr (std::is_same_v<H, hakios_metal_buffer>) {
                    copies[i] = snapshotBuf(a[i]);
                } else if constexpr (std::is_same_v<H, hakios_metal_texture>) {
                    copies[i] = snapshotTex(a[i]);
                } else {
                    copies[i] = *a[i];
                }
                ptrs[i] = &copies[i];
            }
        }
    }
    H* const* get() const { return given ? ptrs.data() : nullptr; }
    void release() {   // (redfin hm-perf) the copies' references let go, the storage kept
        copies.clear();
        ptrs.clear();
        given = false;
    }
};
template <class T>
std::vector<T> copyOf(const T* a, unsigned n) { return a != nullptr ? std::vector<T>(a, a + n) : std::vector<T>(); }
// (redfin hm-perf) into V, its storage kept (HM_DEFER_POOL's reused copies)
template <class T>
void copyInto(std::vector<T>& v, const T* a, unsigned n) {
    if (a != nullptr) v.assign(a, a + n);
    else v.clear();
}
// (redfin hm-perf) HM_DEFER_POOL (default 1; 0: a new copy a post, as ws-hm-defer): a deferred draw's copy of its
// arguments (DrawCopy, the vertex-texture tables) taken from a free list and put back once the queue's thread has run
// it, its vectors' storage kept; the job captures one pointer, so its std::function holds it in place. A draw post was
// some 12 heap allocations (the shared copy, ten vectors, the std::function) on CoreAnimation's render thread.
std::atomic<int> gDeferPoolSet{-1};
bool deferPoolOn() {
    int v = gDeferPoolSet.load(std::memory_order_relaxed);
    if (v < 0) {
        const char* e = getenv("HM_DEFER_POOL");
        v = e == nullptr || e[0] == 0 || atoi(e) != 0;
        gDeferPoolSet.store(v, std::memory_order_relaxed);
    }
    return v != 0;
}
template <class T>
class PostPool {
public:
    T* get() {
        {
            std::lock_guard<std::mutex> g(m_);
            if (!free_.empty()) {
                T* t = free_.back();
                free_.pop_back();
                return t;
            }
        }
        return new T;
    }
    // T's references let go (on the caller's thread, outside the lock), its storage kept for the next post
    void put(T* t) {
        prof::Scope sc(prof::kDeferRelease);
        t->release();
        {
            std::lock_guard<std::mutex> g(m_);
            if (free_.size() < kKeep) {
                free_.push_back(t);
                return;
            }
        }
        delete t;
    }
    void putBatch(std::vector<T*>& batch) {
        prof::Scope sc(prof::kDeferRelease);
        for (T* t : batch) t->release();
        std::vector<T*> excess;
        {
            std::lock_guard<std::mutex> g(m_);
            for (T* t : batch) {
                if (free_.size() < kKeep) free_.push_back(t);
                else excess.push_back(t);
            }
        }
        batch.clear();
        for (T* t : excess) delete t;
    }
private:
    static constexpr size_t kKeep = 512;
    std::mutex m_;
    std::vector<T*> free_;
};
template <class T>
const T* ptrOf(const std::vector<T>& v, const T* original) { return original != nullptr ? v.data() : nullptr; }
// a render pass and the textures and buffer it names (made in place: it points into itself)
struct PassCopy {
    hakios_metal_render_pass pass;
    hakios_metal_texture color0, depth, stencil, more[7];
    hakios_metal_buffer visibility;
    bool given = false;
    void take(const hakios_metal_render_pass* p) {
        if (p == nullptr) return;
        given = true;
        pass = *p;
        if (p->color0 != nullptr) { color0 = snapshotTex(p->color0); pass.color0 = &color0; }
        if (p->depth != nullptr) { depth = snapshotTex(p->depth); pass.depth = &depth; }
        if (p->stencil != nullptr) { stencil = snapshotTex(p->stencil); pass.stencil = &stencil; }
        for (int i = 0; i < 7; i++) {
            if (p->more[i].texture != nullptr) { more[i] = snapshotTex(p->more[i].texture); pass.more[i].texture = &more[i]; }
        }
        if (p->visibility != nullptr) { visibility = snapshotBuf(p->visibility); pass.visibility = &visibility; }
    }
    const hakios_metal_render_pass* get() const { return given ? &pass : nullptr; }
    void release() {   // (redfin hm-perf)
        color0 = depth = stencil = hakios_metal_texture{};
        for (auto& m : more) m = hakios_metal_texture{};
        visibility = hakios_metal_buffer{};
        given = false;
    }
};
// a draw done on the queue's thread is refused there: what the caller would have done with a refusal, done there
void refusedThere(hakios_metal_cb* cb, int r) {
    if (r == 0) return;
    // (redfin ws-hm-defer) into the plug-in's log too (the notice sink), the first 20 and then every 100th: the caller's
    // own "refused:" line is not printed for a draw it did not wait for (its HM_FAILLOG line still comes at completion)
    static std::atomic<uint32_t> said{0};
    const uint32_t n = said.fetch_add(1);
    if (n < 20 || n % 100 == 0) render::notify("refused on the deferred thread (#" + std::to_string(n + 1) + "): " + lastError);
    else std::fprintf(stderr, "HakiosMetal: refused (deferred): %s\n", lastError.c_str());
    cb->cb->refuseWork(lastError);
}
}  // namespace


extern "C" {

hakios_metal_queue* hakios_metal_queue_new(hakios_metal_device* d) {
    std::string why;
    auto q = CommandQueue::make(*d->gpu, &why);
    if (q == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_queue;
    r->queue = std::move(q);
    return r;
}

void hakios_metal_queue_free(hakios_metal_queue* q) { delete q; }

void hakios_metal_queue_set_deferred(hakios_metal_queue* q, int on) { hakios_metal_queue_set_deferred2(q, on, nullptr); }

// (redfin ws-hm-defer) the thread named NAME (NULL: "hakios.metal.defer")
void hakios_metal_queue_set_deferred2(hakios_metal_queue* q, int on, const char* name) {
    if (on && q->deferrer == nullptr) q->deferrer = std::make_shared<Deferrer>(name);
    if (!on) q->deferrer.reset();
}

int hakios_metal_queue_deferred(hakios_metal_queue* q) { return q->deferrer != nullptr ? 1 : 0; }

int hakios_metal_queue_defer_thread(hakios_metal_queue* q, char* name, unsigned long size, int* policy, int* priority, int* qos, int* applied) {
    if (q->deferrer == nullptr) return -1;
    q->deferrer->describe(name, size_t(size), policy, priority, qos, applied);
    return 0;
}

int hakios_metal_cb_defer_thread(hakios_metal_cb* cb, char* name, unsigned long size, int* policy, int* priority, int* qos, int* applied) {
    if (cb == nullptr || cb->deferrer == nullptr) return -1;
    cb->deferrer->describe(name, size_t(size), policy, priority, qos, applied);
    return 0;
}

int hakios_metal_cb_deferred(hakios_metal_cb* cb) { return cb->deferrer != nullptr ? 1 : 0; }

int hakios_metal_cb_pending(hakios_metal_cb* cb) { return cb->deferrer != nullptr ? cb->pending->pending.load() : 0; }

void hakios_metal_cb_post(hakios_metal_cb* cb, void (*fn)(void*), void* context) {
    if (fn == nullptr) return;
    if (deferring(cb)) { markPosted(cb); return cb->deferrer->post(cb->pending, [fn, context] { fn(context); }); }
    fn(context);
}

int hakios_metal_cb_defer_stats(hakios_metal_cb* cb, int64_t* work_ns, unsigned* jobs, unsigned* depth_at_commit) {
    if (work_ns) *work_ns = 0;
    if (jobs) *jobs = 0;
    if (depth_at_commit) *depth_at_commit = 0;
    if (cb->deferrer == nullptr) return -1;
    syncOne(cb);
    const DeferTally& t = *cb->pending;
    if (work_ns) *work_ns = t.workNs.load();
    if (jobs) *jobs = t.jobs.load();
    if (depth_at_commit) *depth_at_commit = t.depthAtCommit.load();
    return 0;
}

void hakios_metal_defer_counts(unsigned long long out[6]) {
    out[0] = gDeferBusyNs.load();
    out[1] = gDeferJobs.load();
    out[2] = gDeferWaits.load();
    out[3] = gDeferWaitNs.load();
    out[4] = gDeferPosts.load();
    out[5] = gDeferMaxDepth.exchange(0);
}

hakios_metal_cb* hakios_metal_cb_new(hakios_metal_queue* q) {
    auto* r = new hakios_metal_cb;
    r->cb = q->queue->commandBuffer();
    r->deferrer = q->deferrer;
    return r;
}

void hakios_metal_cb_free(hakios_metal_cb* cb) {
    if (cb->cbActive && cb->deferrer != nullptr) {
        cb->cbActive = false;
        cb->deferrer->cbEnd();
    }
    syncOne(cb);
    // one in flight is waited for first: its callback is handed this very pointer. One already completed is not, and
    // must not be: the last reference may go inside its own callback (an Objective-C object released there), and
    // waiting there for the end of what is running would wait forever.
    CommandBuffer::Status s = cb->cb->status();
    if (s == CommandBuffer::kCommitted || s == CommandBuffer::kScheduled) {
        cb->cb->waitUntilCompleted();
    }
    delete cb;
}

int hakios_metal_cb_copy(hakios_metal_cb* cb, hakios_metal_buffer* from, uint64_t fromOffset, hakios_metal_buffer* to,
                         uint64_t toOffset, uint64_t length) {
    if (deferring(cb) && from != nullptr && to != nullptr) {
        std::shared_ptr<Buffer> f = liveBuf(from), t = liveBuf(to);
        cb->deferrer->post(cb->pending, [cb, f = std::move(f), fromOffset, t = std::move(t), toOffset, length] {
            hakios_metal_buffer fh{f}, th{t};
            refusedThere(cb, hakios_metal_cb_copy(cb, &fh, fromOffset, &th, toOffset, length));
        });
        return 0;
    }
    syncAll(cb);
    auto fl = liveBuf(from), tl = liveBuf(to);
    if (!cb->cb->copy(*fl, fromOffset, *tl, toOffset, length)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    // the buffers live until the GPU is done with them, whatever the caller frees meanwhile
    cb->cb->keep(fl);
    cb->cb->keep(tl);
    return 0;
}

int hakios_metal_cb_fill(hakios_metal_cb* cb, hakios_metal_buffer* b, uint64_t offset, uint64_t length, uint8_t value) {
    if (deferring(cb) && b != nullptr) {
        std::shared_ptr<Buffer> buf = liveBuf(b);
        cb->deferrer->post(cb->pending, [cb, buf = std::move(buf), offset, length, value] {
            hakios_metal_buffer bh{buf};
            refusedThere(cb, hakios_metal_cb_fill(cb, &bh, offset, length, value));
        });
        return 0;
    }
    syncAll(cb);
    auto bl = liveBuf(b);
    if (!cb->cb->fill(*bl, offset, length, value)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keep(bl);
    return 0;
}

int hakios_metal_cb_blit(hakios_metal_cb* cb, hakios_metal_texture* from, unsigned fromLevel, unsigned sx, unsigned sy, unsigned sw, unsigned sh,
                         hakios_metal_texture* to, unsigned toLevel, unsigned dx, unsigned dy, unsigned dw, unsigned dh, int linear) {
    if (deferring(cb) && from != nullptr && to != nullptr) {
        std::shared_ptr<Texture> f = liveTex(from), t = liveTex(to);
        cb->deferrer->post(cb->pending, [cb, f = std::move(f), fromLevel, sx, sy, sw, sh, t = std::move(t), toLevel, dx, dy, dw, dh, linear] {
            hakios_metal_texture fh{f}, th{t};
            refusedThere(cb, hakios_metal_cb_blit(cb, &fh, fromLevel, sx, sy, sw, sh, &th, toLevel, dx, dy, dw, dh, linear));
        });
        return 0;
    }
    syncAll(cb);
    auto fl = liveTex(from), tl = liveTex(to);
    if (!cb->cb->blit(*fl, fromLevel, render::BlitRect{sx, sy, sw, sh}, *tl, toLevel, render::BlitRect{dx, dy, dw, dh}, linear != 0)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keepAlive(fl);
    cb->cb->keepAlive(tl);
    return 0;
}

int hakios_metal_cb_blit_rotated(hakios_metal_cb* cb, hakios_metal_texture* from, hakios_metal_texture* to, unsigned rotation) {
    if (deferring(cb) && from != nullptr && to != nullptr) {
        std::shared_ptr<Texture> f = liveTex(from), t = liveTex(to);
        cb->deferrer->post(cb->pending, [cb, f = std::move(f), t = std::move(t), rotation] {
            hakios_metal_texture fh{f}, th{t};
            refusedThere(cb, hakios_metal_cb_blit_rotated(cb, &fh, &th, rotation));
        });
        return 0;
    }
    syncAll(cb);
    render::Options o;
    o.rotate2d = uint8_t(rotation > 5 ? 6 : rotation);   // (a value past 5 still refused by encodeBlit, not wrapped into range)
    auto fl = liveTex(from), tl = liveTex(to);
    const Texture &f = *fl, &t = *tl;
    if (!cb->cb->blit(f, 0, render::BlitRect{0, 0, f.width(), f.height()}, t, 0, render::BlitRect{0, 0, t.width(), t.height()}, false, o)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keepAlive(fl);
    cb->cb->keepAlive(tl);
    return 0;
}

void hakios_metal_cb_skip_refused(hakios_metal_cb* cb, int on) {
    if (deferring(cb) && (!deferOptOn() || cb->anyPosted)) { markPosted(cb); return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setSkipRefused(on != 0); }); }
    cb->cb->setSkipRefused(on != 0);
}

void hakios_metal_cb_set_profile(hakios_metal_cb* cb, int on) {
    if (deferring(cb) && (!deferOptOn() || cb->anyPosted)) { markPosted(cb); return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setProfile(on != 0); }); }
    cb->cb->setProfile(on != 0);
}

int hakios_metal_cb_pass_time(hakios_metal_cb* cb, unsigned i, unsigned* kind, unsigned* width, unsigned* height, unsigned* draws, double* us) {
    syncOne(cb);
    const std::vector<CommandBuffer::PassTime> t = cb->cb->passTimes();
    if (i >= t.size()) return i == 0 ? 0 : -1;
    if (kind) *kind = t[i].kind;
    if (width) *width = t[i].width;
    if (height) *height = t[i].height;
    if (draws) *draws = t[i].draws;
    if (us) *us = t[i].us;
    return int(t.size());
}

void hakios_metal_cb_counts(hakios_metal_cb* cb, unsigned* passes, unsigned* draws, unsigned* dispatches, unsigned* copies, unsigned* clears) {
    syncOne(cb);
    const CommandBuffer::Counts& c = cb->cb->counts();
    if (passes) *passes = c.passes;
    if (draws) *draws = c.draws;
    if (dispatches) *dispatches = c.dispatches;
    if (copies) *copies = c.copies;
    if (clears) *clears = c.clears;
}

void hakios_metal_cb_set_gmem(hakios_metal_cb* cb, int on) {
    if (deferring(cb) && (!deferOptOn() || cb->anyPosted)) { markPosted(cb); return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmem(on != 0); }); }
    cb->cb->setGmem(on != 0);
}

void hakios_metal_cb_set_gmem_off(hakios_metal_cb* cb, unsigned bits) {
    if (deferring(cb) && (!deferOptOn() || cb->anyPosted)) { markPosted(cb); return cb->deferrer->post(cb->pending, [cb, bits] { cb->cb->setGmemOff(bits); }); }
    cb->cb->setGmemOff(bits);
}

void hakios_metal_cb_set_gmem_tuned(hakios_metal_cb* cb, int on) {
    if (deferring(cb) && (!deferOptOn() || cb->anyPosted)) { markPosted(cb); return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmemTuned(on != 0); }); }
    cb->cb->setGmemTuned(on != 0);
}

void hakios_metal_cb_set_gmem_min_draws(hakios_metal_cb* cb, unsigned draws) {
    if (deferring(cb) && (!deferOptOn() || cb->anyPosted)) { markPosted(cb); return cb->deferrer->post(cb->pending, [cb, draws] { cb->cb->setGmemMinDraws(draws); }); }
    cb->cb->setGmemMinDraws(draws);
}

void hakios_metal_cb_set_gmem_auto(hakios_metal_cb* cb, int on) {   // (redfin ws-hm-ubwc) HM_GMEM=auto
    if (deferring(cb) && (!deferOptOn() || cb->anyPosted)) { markPosted(cb); return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmemAuto(on != 0); }); }
    cb->cb->setGmemAuto(on != 0);
}

void hakios_metal_cb_set_gmem_max_tiles(hakios_metal_cb* cb, unsigned tiles) {
    if (deferring(cb) && (!deferOptOn() || cb->anyPosted)) { markPosted(cb); return cb->deferrer->post(cb->pending, [cb, tiles] { cb->cb->setGmemMaxTiles(tiles); }); }
    cb->cb->setGmemMaxTiles(tiles);
}

void hakios_metal_cb_set_gmem_binning(hakios_metal_cb* cb, int on) {
    if (deferring(cb) && (!deferOptOn() || cb->anyPosted)) { markPosted(cb); return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setGmemBinning(on != 0); }); }
    cb->cb->setGmemBinning(on != 0);
}

void hakios_metal_cb_set_null_fs_textures(hakios_metal_cb* cb, int on) {
    if (deferring(cb) && (!deferOptOn() || cb->anyPosted)) { markPosted(cb); return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setNullFsTextures(on != 0); }); }
    cb->cb->setNullFsTextures(on != 0);
}

void hakios_metal_cb_set_trace_draws(hakios_metal_cb* cb, int mode) {   // (redfin hm-trace)
    if (deferring(cb) && (!deferOptOn() || cb->anyPosted)) { markPosted(cb); return cb->deferrer->post(cb->pending, [cb, mode] { cb->cb->setTraceDraws(mode); }); }
    cb->cb->setTraceDraws(mode);
}

void hakios_metal_cb_trace_draw_cpu(hakios_metal_cb* cb, double us) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, us] { cb->cb->traceDrawCpu(us); });
    cb->cb->traceDrawCpu(us);
}

int hakios_metal_cb_trace_draw(hakios_metal_cb* cb, unsigned i, const char** name, unsigned* fsWords, unsigned* pass, unsigned area[4], int* gmem,
                               double* gpuUs, double* cpuUs) {
    syncOne(cb);
    if (cb->traceDraws.empty() || i == 0) cb->traceDraws = cb->cb->traceDraws();
    if (i >= cb->traceDraws.size()) return i == 0 ? 0 : -1;
    const CommandBuffer::TraceDraw& t = cb->traceDraws[i];
    if (name) *name = t.name.c_str();
    if (fsWords) *fsWords = t.fsWords;
    if (pass) *pass = t.pass;
    for (int k = 0; area != nullptr && k < 4; k++) area[k] = t.area[k];
    if (gmem) *gmem = t.gmem ? 1 : 0;
    if (gpuUs) *gpuUs = t.gpuUs;
    if (cpuUs) *cpuUs = t.cpuUs;
    return int(cb->traceDraws.size());
}

void hakios_metal_cb_set_profile_draws(hakios_metal_cb* cb, int on) {
    if (deferring(cb) && (!deferOptOn() || cb->anyPosted)) { markPosted(cb); return cb->deferrer->post(cb->pending, [cb, on] { cb->cb->setProfileDraws(on != 0); }); }
    cb->cb->setProfileDraws(on != 0);
}

int hakios_metal_cb_draw_place(hakios_metal_cb* cb, unsigned i, unsigned* pass, unsigned area[4]) {
    syncOne(cb);
    if (cb->drawTimes.empty()) cb->drawTimes = cb->cb->drawTimes();
    if (i >= cb->drawTimes.size()) return -1;
    if (pass) *pass = cb->drawTimes[i].pass;
    for (int k = 0; area != nullptr && k < 4; k++) area[k] = cb->drawTimes[i].area[k];
    return int(cb->drawTimes.size());
}

int hakios_metal_cb_draw_time(hakios_metal_cb* cb, unsigned i, const char** name, double* us) {
    syncOne(cb);
    if (cb->drawTimes.empty() || i == 0) cb->drawTimes = cb->cb->drawTimes();
    if (i >= cb->drawTimes.size()) return i == 0 ? 0 : -1;
    if (name) *name = cb->drawTimes[i].name.c_str();
    if (us) *us = cb->drawTimes[i].us;
    return int(cb->drawTimes.size());
}

void hakios_metal_cb_gmem_counts(hakios_metal_cb* cb, unsigned* passes, unsigned* tiles) {
    syncOne(cb);
    if (passes) *passes = cb->cb->counts().gmemPasses;
    if (tiles) *tiles = cb->cb->counts().tiles;
}

const char* hakios_metal_cb_gmem_refusal(hakios_metal_cb* cb) {
    syncOne(cb); return cb->cb->gmemRefusal().c_str(); }

const char* hakios_metal_cb_pass_sysmem_why(hakios_metal_cb* cb, unsigned i) {
    syncOne(cb); return cb->cb->passSysmemWhy(i); }

int hakios_metal_cb_pass_attachments(hakios_metal_cb* cb, unsigned i, unsigned* attached, unsigned* touched) {
    syncOne(cb);
    const std::vector<CommandBuffer::PassTime> t = cb->cb->passTimes();
    if (i >= t.size()) return -1;
    *attached = t[i].attached;
    *touched = t[i].touched;
    return 0;
}

int hakios_metal_cb_pass_info(hakios_metal_cb* cb, unsigned i, unsigned* format, unsigned* tiling, unsigned long long* cleared, unsigned long long* loaded,
                              unsigned long long* stored) {
    syncOne(cb);
    const std::vector<CommandBuffer::PassTime> t = cb->cb->passTimes();
    if (i >= t.size()) return -1;
    if (format) *format = t[i].format;
    if (tiling) *tiling = t[i].tiling;
    if (cleared) *cleared = t[i].clearBytes;
    if (loaded) *loaded = t[i].loadBytes;
    if (stored) *stored = t[i].storeBytes;
    return int(t.size());
}

int hakios_metal_cb_pass_actions(hakios_metal_cb* cb, unsigned i, unsigned* load, unsigned* store) {
    syncOne(cb);
    const std::vector<CommandBuffer::PassTime> t = cb->cb->passTimes();
    if (i >= t.size()) return -1;
    if (load) *load = t[i].loadAction;
    if (store) *store = t[i].storeAction;
    return int(t.size());
}

int hakios_metal_cb_pass_tiles(hakios_metal_cb* cb, unsigned i) {
    syncOne(cb);
    const std::vector<CommandBuffer::PassTime> t = cb->cb->passTimes();
    return i < t.size() ? int(t[i].tiles) : -1;
}

int hakios_metal_cb_refuse(hakios_metal_cb* cb, const char* why) {
    if (deferring(cb)) {
        std::string w = why != nullptr ? why : "refused";
        cb->deferrer->post(cb->pending, [cb, w] { cb->cb->refuseWork(w); });
        return -1;
    }
    cb->cb->refuseWork(why != nullptr ? why : "refused");
    return -1;
}

unsigned hakios_metal_cb_skipped(hakios_metal_cb* cb, const char** last) {
    syncOne(cb);
    if (last != nullptr) *last = cb->cb->lastSkipped().c_str();
    return cb->cb->skipped();
}

int hakios_metal_cb_generate_mipmaps(hakios_metal_cb* cb, hakios_metal_texture* t) {
    if (deferring(cb) && t != nullptr) {
        std::shared_ptr<Texture> tex = liveTex(t);
        cb->deferrer->post(cb->pending, [cb, tex = std::move(tex)] {
            hakios_metal_texture th{tex};
            refusedThere(cb, hakios_metal_cb_generate_mipmaps(cb, &th));
        });
        return 0;
    }
    syncAll(cb);
    auto tl = liveTex(t);
    if (!cb->cb->generateMipmaps(*tl)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    cb->cb->keepAlive(tl);
    return 0;
}

namespace {
// the dispatches' shared half: the bindings from the C tables, the dispatch itself (DO), and what has to live until
// the GPU is done with it
// (GPU-26) Inspect bound textures against K's sampled texture slots. If any bound texture requests native in-place
// YCbCr lowering (format 500 or P010), fill *ycOut, bind any P010 chroma plane views into free texture slots on *b,
// keep those views alive on *cb, and return true. Fast-path returns false in a few instructions when none are present.
static bool prepareYcbcrBindings(const Kernel& k, Bindings* b, CommandBuffer* cb, YcbcrLowering* ycOut, std::string* why) {
    const size_t limit = std::min<size_t>(b->textures.size(), std::min<size_t>(k.numTextureSlots, kMaxTextureSlots));
    bool any = false;
    for (size_t i = 0; i < limit; i++) {
        const Texture* t = b->textures[i];
        if (t != nullptr && t->ycbcrLowerMode() != kYcbcrNone && k.textures[i].kind == kTexSampled) {
            any = true;
            break;
        }
    }
    if (!any) return false;
    uint32_t usedMask = 0;
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        if (k.textures[i].kind != kTexNone) usedMask |= 1u << i;
    }
    YcbcrLowering yc{};
    bool anyP010 = false;
    for (size_t i = 0; i < limit; i++) {
        const Texture* t = b->textures[i];
        if (t == nullptr || t->ycbcrLowerMode() == kYcbcrNone || k.textures[i].kind != kTexSampled) continue;
        YcbcrSlot& s = yc.slots[i];
        s.mode = t->ycbcrLowerMode();
        s.matrix = t->ycbcr().matrix;
        s.full = t->ycbcr().full ? 1 : 0;
        if (s.mode == kYcbcrP010Raw || s.mode == kYcbcrP010Rgb) {
            anyP010 = true;
            const std::shared_ptr<Texture>& chroma = t->p010Chroma();
            if (chroma == nullptr) {
                *why = "in-place P010 texture missing chroma plane view";
                return false;
            }
            uint32_t aux = kMaxTextureSlots;
            for (uint32_t c = k.numTextureSlots; c < kMaxTextureSlots; c++) {
                if (((usedMask >> c) & 1u) == 0) { aux = c; break; }
            }
            if (aux >= kMaxTextureSlots) {
                for (uint32_t c = 0; c < kMaxTextureSlots; c++) {
                    if (((usedMask >> c) & 1u) == 0) { aux = c; break; }
                }
            }
            if (aux >= kMaxTextureSlots) {
                *why = "no spare texture slot (< 16) for in-place P010 chroma plane";
                return false;
            }
            usedMask |= 1u << aux;
            s.auxSlot = uint8_t(aux);
            if (b->textures.size() <= aux) b->textures.resize(aux + 1, nullptr);
            b->textures[aux] = chroma.get();
            cb->keep(chroma->buffer());
            cb->keepAlive(chroma);
        }
    }
    if (anyP010) {
        const size_t sLim = std::min<size_t>(b->samplers.size(), 16);
        for (size_t s = 0; s < sLim; s++) {
            if (b->samplers[s] != nullptr && (b->samplers[s]->words[1] & a6xx::A6XX_TEX_SAMP_1_UNNORM_COORDS) != 0) {
                yc.unnormSamplers |= uint16_t(1u << s);
            }
        }
    }
    *ycOut = yc;
    return true;
}

static std::shared_ptr<CompiledKernel> kernelForYcbcr(hakios_metal_kernel* k, bool nonUniform, const YcbcrLowering& yc, std::string* why) {
    std::lock_guard<std::mutex> lg(k->nuLock);
    for (const KernelYcVariant& v : k->ycVariants) {
        if (v.nonUniform == nonUniform && v.yc == yc) return v.kernel;
    }
    if (k->bitcode.empty()) {
        *why = "in-place YCbCr compute dispatch requires AIR bitcode";
        return nullptr;
    }
    std::unique_ptr<CompiledKernel> compiled = compileAir(k->bitcode.data(), k->bitcode.size(), why, k->constants, nonUniform, &yc);
    if (compiled == nullptr) return nullptr;
    std::shared_ptr<CompiledKernel> out = std::move(compiled);
    k->ycVariants.push_back(KernelYcVariant{nonUniform, yc, out});
    return out;
}

int dispatchWith(hakios_metal_cb* cb, hakios_metal_kernel* hk, std::shared_ptr<CompiledKernel> ck, bool nonUniform, hakios_metal_buffer* const* buffers, const uint64_t* offsets, unsigned count,
                 hakios_metal_texture* const* textures, unsigned textureCount, hakios_metal_sampler* const* samplers, unsigned samplerCount,
                 const std::function<bool(const CompiledKernel&, const Bindings&)>& dispatch) {
    Bindings b;
    b.buffers.resize(count);
    for (unsigned i = 0; i < count; i++) {
        if (buffers[i] != nullptr) {
            auto lb = liveBuf(buffers[i]);
            b.buffers[i] = Binding{lb.get(), offsets != nullptr ? offsets[i] : 0};
        }
    }
    b.textures.resize(textureCount, nullptr);
    for (unsigned i = 0; i < textureCount; i++) {
        if (textures[i] != nullptr) b.textures[i] = liveTex(textures[i]).get();
    }
    b.samplers.resize(samplerCount, nullptr);
    for (unsigned i = 0; i < samplerCount; i++) {
        if (samplers[i] != nullptr) b.samplers[i] = &samplers[i]->sampler;
    }
    // the kernel's own constexpr samplers at the indices the front end gave them (past the API's)
    for (const auto& [index, sampler] : ck->inlineSamplers) {
        if (b.samplers.size() <= index) b.samplers.resize(index + 1, nullptr);
        b.samplers[index] = &sampler;
    }
    // the encoder's threadgroup memory goes past the kernel's static arrays, where the front end put the argument
    if (ck->hasThreadgroupArg) b.sharedBytes = ck->threadgroupArgBase + cb->threadgroupLength;
    // the members of its argument buffers, from what the sets hold, at the indices the front end gave them
    std::vector<std::shared_ptr<const void>> members;
    std::string whyMembers;
    if (!bindArgumentBuffers(ck->resources, &b, &members, &whyMembers)) {
        failed(whyMembers);
        cb->cb->refuse(whyMembers);
        return -1;
    }
    for (auto& m : members) cb->cb->keepAlive(std::move(m));
    YcbcrLowering yc{};
    std::string whyYc;
    if (prepareYcbcrBindings(ck->kernel, &b, cb->cb.get(), &yc, &whyYc)) {
        ck = kernelForYcbcr(hk, nonUniform, yc, &whyYc);
        if (ck == nullptr) {
            failed(whyYc);
            cb->cb->refuse(whyYc);
            return -1;
        }
        for (const auto& [index, sampler] : ck->inlineSamplers) {
            if (b.samplers.size() <= index) b.samplers.resize(index + 1, nullptr);
            b.samplers[index] = &sampler;
        }
    } else if (!whyYc.empty()) {
        failed(whyYc);
        cb->cb->refuse(whyYc);
        return -1;
    }
    if (!dispatch(*ck, b)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    for (unsigned i = 0; i < count; i++) {
        if (buffers[i] != nullptr) cb->cb->keep(liveBuf(buffers[i]));
    }
    // the textures' memory as the buffers': kept until the GPU is done, whatever the caller frees meanwhile (the
    // dispatch keeps the Buffer already; the Texture object itself is kept so that a freed handle leaves nothing dangling)
    for (unsigned i = 0; i < textureCount; i++) {
        if (textures[i] != nullptr) {
            auto lt = liveTex(textures[i]);
            if (lt != nullptr) {
                cb->cb->keep(lt->buffer());
                cb->cb->keepAlive(lt);
            }
        }
    }
    cb->cb->keepAlive(ck);   // the words the dispatch names live until the GPU is done with them
    return 0;
}
}  // namespace

int hakios_metal_cb_dispatch2(hakios_metal_cb* cb, hakios_metal_kernel* k, const unsigned groups[3], const unsigned threads[3],
                              hakios_metal_buffer* const* buffers, const uint64_t* offsets, unsigned count,
                              hakios_metal_texture* const* textures, unsigned textureCount,
                              hakios_metal_sampler* const* samplers, unsigned samplerCount) {
    syncAll(cb);
    const uint32_t g[3] = {groups[0], groups[1], groups[2]}, t[3] = {threads[0], threads[1], threads[2]};
    return dispatchWith(cb, k, k->kernel, false, buffers, offsets, count, textures, textureCount, samplers, samplerCount,
                        [&](const CompiledKernel& active, const Bindings& b) { return cb->cb->dispatch(active.kernel, g, t, b); });
}

int hakios_metal_cb_dispatch_threads(hakios_metal_cb* cb, hakios_metal_kernel* k, const unsigned gridThreads[3], const unsigned threads[3],
                                     hakios_metal_buffer* const* buffers, const uint64_t* offsets, unsigned count,
                                     hakios_metal_texture* const* textures, unsigned textureCount,
                                     hakios_metal_sampler* const* samplers, unsigned samplerCount) {
    syncAll(cb);
    if (threads[0] == 0 || threads[1] == 0 || threads[2] == 0) {
        failed("zero threadgroup dimension in dispatchThreads");
        return -1;
    }
    if (gridThreads[0] == 0 || gridThreads[1] == 0 || gridThreads[2] == 0) return 0;
    const bool even = (gridThreads[0] % threads[0] == 0) && (gridThreads[1] % threads[1] == 0) && (gridThreads[2] % threads[2] == 0);
    if (even) {
        const unsigned g[3] = {gridThreads[0] / threads[0], gridThreads[1] / threads[1], gridThreads[2] / threads[2]};
        return hakios_metal_cb_dispatch2(cb, k, g, threads, buffers, offsets, count, textures, textureCount, samplers, samplerCount);
    }
    std::shared_ptr<CompiledKernel> nu;
    {
        std::lock_guard<std::mutex> lg(k->nuLock);
        if (k->nonUniform == nullptr) {
            if (k->bitcode.empty()) {
                failed("non-uniform dispatchThreads requires AIR bitcode");
                return -1;
            }
            std::string why;
            std::unique_ptr<CompiledKernel> compiled = compileAir(k->bitcode.data(), k->bitcode.size(), &why, k->constants, true);
            if (compiled == nullptr) {
                failed(why);
                return -1;
            }
            k->nonUniform = std::move(compiled);
        }
        nu = k->nonUniform;
    }
    const uint32_t g[3] = {
        (gridThreads[0] + threads[0] - 1u) / threads[0],
        (gridThreads[1] + threads[1] - 1u) / threads[1],
        (gridThreads[2] + threads[2] - 1u) / threads[2],
    };
    const uint32_t t[3] = {threads[0], threads[1], threads[2]};
    compute::Options opts;
    opts.gridThreads[0] = gridThreads[0];
    opts.gridThreads[1] = gridThreads[1];
    opts.gridThreads[2] = gridThreads[2];
    return dispatchWith(cb, k, nu, true, buffers, offsets, count, textures, textureCount, samplers, samplerCount,
                        [&](const CompiledKernel& active, const Bindings& b) { return cb->cb->dispatch(active.kernel, g, t, b, nullptr, opts); });
}

int hakios_metal_cb_dispatch_indirect(hakios_metal_cb* cb, hakios_metal_kernel* k, hakios_metal_buffer* args, uint64_t argsOffset, const unsigned threads[3],
                                      hakios_metal_buffer* const* buffers, const uint64_t* offsets, unsigned count,
                                      hakios_metal_texture* const* textures, unsigned textureCount,
                                      hakios_metal_sampler* const* samplers, unsigned samplerCount) {
    syncAll(cb);
    const uint32_t t[3] = {threads[0], threads[1], threads[2]};
    const int r = dispatchWith(cb, k, k->kernel, false, buffers, offsets, count, textures, textureCount, samplers, samplerCount,
                               [&](const CompiledKernel& active, const Bindings& b) { return cb->cb->dispatchIndirect(active.kernel, *args->buffer, argsOffset, t, b); });
    if (r == 0) cb->cb->keep(args->buffer);   // the GPU reads the counts out of it as it runs
    return r;
}

void hakios_metal_cb_set_threadgroup_length(hakios_metal_cb* cb, unsigned length) {
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, length] { cb->threadgroupLength = length; });
    cb->threadgroupLength = length;
}

int hakios_metal_cb_append(hakios_metal_cb* cb, hakios_metal_cb* other) {
    syncAll(cb);
    if (!cb->cb->append(*other->cb)) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    return 0;
}

void hakios_metal_cb_set_indirect(hakios_metal_cb* cb, hakios_metal_buffer* args, uint64_t offset) {
    if (deferring(cb)) {
        std::shared_ptr<Buffer> b = args != nullptr ? args->buffer : nullptr;
        return cb->deferrer->post(cb->pending, [cb, b, offset] { cb->indirect = b; cb->indirectOffset = offset; });
    }
    cb->indirect = args != nullptr ? args->buffer : nullptr;
    cb->indirectOffset = offset;
}

int hakios_metal_cb_dispatch(hakios_metal_cb* cb, hakios_metal_kernel* k, const unsigned groups[3], const unsigned threads[3],
                             hakios_metal_buffer* const* buffers, const uint64_t* offsets, unsigned count) {
    return hakios_metal_cb_dispatch2(cb, k, groups, threads, buffers, offsets, count, nullptr, 0, nullptr, 0);
}

// --- the render path: a program of two stages, and one draw of it -------------------------------------------------------

static hakios_metal_program* programOf(std::shared_ptr<CompiledStage> vs, std::shared_ptr<CompiledStage> fs, unsigned colorPixelFormat) {
    std::string why;
    std::unique_ptr<CompiledProgram> p = linkProgram(std::move(vs), std::move(fs), PixelFormat(colorPixelFormat), &why);
    if (p == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_program;
    r->program = std::move(p);
    r->color = colorPixelFormat;
    return r;
}

hakios_metal_program* hakios_metal_program_new_bitcode(const void* vsBitcode, size_t vsSize, const void* fsBitcode, size_t fsSize, unsigned colorPixelFormat) {
    return hakios_metal_program_new_bitcode_constants(vsBitcode, vsSize, nullptr, 0, fsBitcode, fsSize, nullptr, 0, colorPixelFormat);
}

hakios_metal_program* hakios_metal_program_new_bitcode_constants(const void* vsBitcode, size_t vsSize, const hakios_metal_constant* vsConstants, unsigned vsCount,
                                                                 const void* fsBitcode, size_t fsSize, const hakios_metal_constant* fsConstants, unsigned fsCount,
                                                                 unsigned colorPixelFormat) {
    std::string why;
    const int64_t trT0 = hakios::trace::nowNs();   // (redfin hm-trace) the whole program: its stages (each an event too) and the link
    struct TraceLink {
        int64_t t0;
        hakios_metal_program** made;
        ~TraceLink() {
            if (hakios::trace::on()) hakios::trace::event("program-new", *made != nullptr ? hakios_metal_program_name(*made) : "(refused)", t0, hakios::trace::nowNs() - t0, 0);
        }
    };
    hakios_metal_program* trMade = nullptr;
    TraceLink trLink{trT0, &trMade};
    const FunctionConstants vsFc = constantsOf(vsConstants, vsCount);
    std::unique_ptr<CompiledStage> vs = compileStage(vsBitcode, vsSize, &why, vsFc);
    if (vs == nullptr) {
        failed(why);
        return nullptr;
    }
    // no fragment bitcode: a pipeline with no fragment function (a depth-only one), which runs null_fs -- a fragment
    // function of our own that writes nothing (tools/kernels/null_fs.ll), compiled as any other so that it links
    if (fsBitcode == nullptr || fsSize == 0) {
        fsBitcode = kernels::null_fs_bc;
        fsSize = sizeof kernels::null_fs_bc;
        fsConstants = nullptr;
        fsCount = 0;
    }
    // the FS's device buffers past the VS's in the one IBO table the two share
    const FunctionConstants fsFc = constantsOf(fsConstants, fsCount);
    const uint32_t fsIboBase = vs->stage.k.numIbos;
    std::unique_ptr<CompiledStage> fs = compileStage(fsBitcode, fsSize, &why, fsFc, fsIboBase);
    if (fs == nullptr) {
        failed(why);
        return nullptr;
    }
    trMade = programOf(std::move(vs), std::move(fs), colorPixelFormat);   // (redfin hm-trace)
    if (trMade != nullptr) {
        auto rc = std::make_shared<ProgramRotCache>();
        if (vsBitcode != nullptr && vsSize != 0) rc->vsBitcode.assign(static_cast<const uint8_t*>(vsBitcode), static_cast<const uint8_t*>(vsBitcode) + vsSize);
        if (fsBitcode != nullptr && fsSize != 0) rc->fsBitcode.assign(static_cast<const uint8_t*>(fsBitcode), static_cast<const uint8_t*>(fsBitcode) + fsSize);
        rc->vsConstants = vsFc;
        rc->fsConstants = fsFc;
        rc->fsIboBase = fsIboBase;
        trMade->rot = std::move(rc);
    }
    return trMade;
}

namespace {
hakios_metal_program* programSpecializeImpl(hakios_metal_program* base, const void* fsBitcode, size_t fsSize, const hakios_metal_constant* fsConstants,
                                            unsigned fsCount, unsigned binding, const void* bytes, size_t length, bool cacheOnly) {
    if (base == nullptr || fsBitcode == nullptr || fsSize == 0 || bytes == nullptr) {
        if (!cacheOnly) failed("a specialisation needs the program, its fragment function's bitcode and the buffer's bytes");
        return nullptr;
    }
    std::string why;
    KnownBuffer known;
    known.binding = binding;
    known.bytes.assign(static_cast<const uint8_t*>(bytes), static_cast<const uint8_t*>(bytes) + length);
    const auto fc = constantsOf(fsConstants, fsCount);
    if (specCtrlOnly()) {
        std::vector<uint8_t> ctrl;
        if (cacheOnly) {
            // (GPU-34) Never translate AIR synchronously on a cache-only probe: a missing control mask implies a cold stage miss.
            if (knownControlMaskCached(fsBitcode, fsSize, fc, binding, length, &ctrl) < 0) {
                return nullptr;
            }
            known.fold = std::move(ctrl);
        } else {
            std::string maskWhy;
            if (knownControlMask(fsBitcode, fsSize, fc, binding, length, &ctrl, &maskWhy) >= 0) {
                known.fold = std::move(ctrl);
            }
        }
    }
    const Program& was = base->program->program;
    const int64_t trT0 = hakios::trace::nowNs();   // (redfin hm-trace)
    struct TraceSpec {
        int64_t t0;
        hakios_metal_program* base;
        size_t length;
        bool active;
        ~TraceSpec() {
            if (active && hakios::trace::on()) hakios::trace::event("program-specialise", hakios_metal_program_name(base), t0, hakios::trace::nowNs() - t0, length);
        }
    } trSpec{trT0, base, length, !cacheOnly};
    std::unique_ptr<CompiledStage> fs = compileStage(fsBitcode, fsSize, &why, fc, was.fsIboBase, &known, 0, nullptr, cacheOnly);
    if (fs == nullptr) {
        if (!cacheOnly) failed(why);
        return nullptr;
    }
    std::unique_ptr<CompiledProgram> p = linkProgram(base->program->vs, std::move(fs), PixelFormat(base->color), &why);
    if (p == nullptr) {
        if (!cacheOnly) failed(why);
        return nullptr;
    }
    // the pipeline's own state, which the base was given after it was linked
    p->program.vertexDescriptor = was.vertexDescriptor;
    p->program.blend = was.blend;
    for (uint32_t i = 0; i + 1 < kMaxColorOutputs; i++) p->program.moreBlend[i] = was.moreBlend[i];
    p->program.samples = was.samples;
    auto* r = new hakios_metal_program;
    r->program = std::move(p);
    r->color = base->color;
    if (base->rot != nullptr) {
        auto rc = std::make_shared<ProgramRotCache>();
        rc->vsBitcode = base->rot->vsBitcode;
        rc->vsConstants = base->rot->vsConstants;
        rc->fsBitcode.assign(static_cast<const uint8_t*>(fsBitcode), static_cast<const uint8_t*>(fsBitcode) + fsSize);
        rc->fsConstants = fc;
        rc->hasKnown = true;
        rc->known = known;
        rc->fsIboBase = was.fsIboBase;
        r->rot = std::move(rc);
    }
    return r;
}
}  // namespace

hakios_metal_program* hakios_metal_program_specialize(hakios_metal_program* base, const void* fsBitcode, size_t fsSize, const hakios_metal_constant* fsConstants,
                                                     unsigned fsCount, unsigned binding, const void* bytes, size_t length) {
    return programSpecializeImpl(base, fsBitcode, fsSize, fsConstants, fsCount, binding, bytes, length, false);
}

hakios_metal_program* hakios_metal_program_specialize_cached(hakios_metal_program* base, const void* fsBitcode, size_t fsSize, const hakios_metal_constant* fsConstants,
                                                            unsigned fsCount, unsigned binding, const void* bytes, size_t length) {
    return programSpecializeImpl(base, fsBitcode, fsSize, fsConstants, fsCount, binding, bytes, length, true);
}

unsigned long long hakios_metal_fills_dropped(void) { return fillsDropped(); }
void hakios_metal_cull_stats(unsigned long long out[8]) {   // (ws-hm-cull)
    uint64_t v[8];
    cullStats(v);
    for (int i = 0; i < 8; i++) out[i] = v[i];
}

void hakios_metal_pool_stats(unsigned long long out[8]) {
    uint64_t s[kPoolKinds + 2];
    poolStats(s);
    for (int i = 0; i < 8; i++) out[i] = s[i];
}
unsigned long long hakios_metal_pool_trim(int force) { return trimAllQueues(force != 0); }
void hakios_metal_rt_cache_stats(unsigned long long out[12]) {   // (ws-hm-pool)
    uint64_t s[12];
    rtCacheStats(s);
    for (int i = 0; i < 12; i++) out[i] = s[i];
}
void hakios_metal_rt_cache_set(hakios_metal_device* d, unsigned long long limitBytes, unsigned slackPct, unsigned long long zeroBytes) {
    Gpu::BoCacheConfig c;
    c.limitBytes = limitBytes;
    c.slackPct = slackPct;
    c.zeroBytes = zeroBytes;
    d->gpu->setBoCache(c);
}
void hakios_metal_heap_set(hakios_metal_device* d, int on, unsigned maxKb) {   // (redfin ui90) HM_HEAP
    Gpu::HeapConfig c = d->gpu->heap();
    c.on = on != 0;
    if (maxKb != 0) c.maxBlock = uint64_t(maxKb) << 10;
    d->gpu->setHeap(c);
}
void hakios_metal_heap_stats(hakios_metal_device* d, unsigned long long out[10]) {
    const Gpu::HeapStats s = d->gpu->heapStats();
    const uint64_t v[10] = {s.slabs, s.slabBytes, s.usedBytes, s.blocks, s.takes, s.gives, s.slabsMade, s.slabsClosed, s.fresh, s.refused};
    for (int i = 0; i < 10; i++) out[i] = v[i];
}

int hakios_metal_known_read_mask(const void* fsBitcode, size_t fsSize, const hakios_metal_constant* fsConstants, unsigned fsCount,
                                 unsigned binding, unsigned char* mask, size_t length) {
    if (fsBitcode == nullptr || fsSize == 0 || mask == nullptr) {
        failed("a read mask needs the fragment function's bitcode and room for the mask");
        return -1;
    }
    std::string why;
    std::vector<uint8_t> m;
    const int n = knownReadMask(fsBitcode, fsSize, constantsOf(fsConstants, fsCount), binding, length, &m, &why);
    if (n < 0) {
        failed(why);
        return -1;
    }
    for (size_t i = 0; i < length; i++) mask[i] = i < m.size() ? m[i] : 1;
    return n;
}

int hakios_metal_known_read_mask_cached(const void* fsBitcode, size_t fsSize, const hakios_metal_constant* fsConstants, unsigned fsCount,
                                        unsigned binding, unsigned char* mask, size_t length) {   // (redfin hm-trace)
    if (fsBitcode == nullptr || fsSize == 0 || mask == nullptr) return -2;
    std::vector<uint8_t> m;
    const int n = knownReadMaskCached(fsBitcode, fsSize, constantsOf(fsConstants, fsCount), binding, length, &m);
    if (n < 0) return -2;
    for (size_t i = 0; i < length; i++) mask[i] = i < m.size() ? m[i] : 1;
    return n;
}

int hakios_metal_known_control_mask(const void* fsBitcode, size_t fsSize, const hakios_metal_constant* fsConstants, unsigned fsCount,
                                     unsigned binding, unsigned char* mask, size_t length) {
    if (fsBitcode == nullptr || fsSize == 0 || mask == nullptr) {
        failed("a control mask needs the fragment function's bitcode and room for the mask");
        return -1;
    }
    std::string why;
    std::vector<uint8_t> m;
    const int n = knownControlMask(fsBitcode, fsSize, constantsOf(fsConstants, fsCount), binding, length, &m, &why);
    if (n < 0) {
        failed(why);
        return -1;
    }
    for (size_t i = 0; i < length; i++) mask[i] = i < m.size() ? m[i] : 1;
    return n;
}

int hakios_metal_known_control_mask_cached(const void* fsBitcode, size_t fsSize, const hakios_metal_constant* fsConstants, unsigned fsCount,
                                            unsigned binding, unsigned char* mask, size_t length) {
    if (fsBitcode == nullptr || fsSize == 0 || mask == nullptr) return -2;
    std::vector<uint8_t> m;
    const int n = knownControlMaskCached(fsBitcode, fsSize, constantsOf(fsConstants, fsCount), binding, length, &m);
    if (n < 0) return -2;
    for (size_t i = 0; i < length; i++) mask[i] = i < m.size() ? m[i] : 1;
    return n;
}

unsigned hakios_metal_program_stage_words(hakios_metal_program* p, unsigned stage) {
    if (p == nullptr || stage > 1) return 0;
    return (stage == 0 ? p->program->program.vs : p->program->program.fs).k.numWords;
}

// (redfin hmv7) HM_HANG_BLAME: the hangs counted against the program a draw with P names (CompiledProgram::program)
unsigned hakios_metal_program_hangs(hakios_metal_program* p) {
    if (p == nullptr || p->program == nullptr) return 0;
    return CommandBuffer::hangsOf(&p->program->program);
}

// FUNCTION of LIBRARY as WANT (a vertex or a fragment function): its bitcode, or nullptr with the reason left
static bool functionBitcode(hakios_metal_library* l, const char* function, MetalFunction::Type want, const uint8_t** bytes, uint64_t* length) {
    const MetalFunction* f = l->lib.find(function != nullptr ? function : "");
    if (f == nullptr || !l->lib.bitcode(*f, bytes, length)) {
        failed(std::string("no function ") + (function ? function : "(null)") + " in the library's " + std::to_string(l->lib.functions().size()));
        return false;
    }
    if (f->type != want) {
        failed(std::string(function) + " is not a " + (want == MetalFunction::kVertex ? "vertex" : "fragment") + " function (TYPE " + std::to_string(f->type) + ")");
        return false;
    }
    return true;
}

hakios_metal_program* hakios_metal_program_new(hakios_metal_library* vsLibrary, const char* vs, hakios_metal_library* fsLibrary, const char* fs,
                                               unsigned colorPixelFormat) {
    const uint8_t* vsBytes = nullptr;
    const uint8_t* fsBytes = nullptr;
    uint64_t vsLength = 0, fsLength = 0;
    if (!functionBitcode(vsLibrary, vs, MetalFunction::kVertex, &vsBytes, &vsLength) || !functionBitcode(fsLibrary, fs, MetalFunction::kFragment, &fsBytes, &fsLength)) {
        return nullptr;
    }
    return hakios_metal_program_new_bitcode(vsBytes, size_t(vsLength), fsBytes, size_t(fsLength), colorPixelFormat);
}

void hakios_metal_program_free(hakios_metal_program* p) { delete p; }
const char* hakios_metal_program_name(hakios_metal_program* p) { return p->program->name.c_str(); }

// STAGE 0 is the vertex stage, 1 the fragment stage; another number has no resources
static const CompiledStage* stageOf(hakios_metal_program* p, unsigned stage) {
    return stage == 0 ? p->program->vs.get() : stage == 1 ? p->program->fs.get() : nullptr;
}

unsigned hakios_metal_program_resource_count(hakios_metal_program* p, unsigned stage) {
    const CompiledStage* s = stageOf(p, stage);
    return s != nullptr ? unsigned(s->resources.size()) : 0;
}

int hakios_metal_program_resource(hakios_metal_program* p, unsigned stage, unsigned i, unsigned* kind, unsigned* index, unsigned* sizeBytes) {
    const CompiledStage* s = stageOf(p, stage);
    if (s == nullptr || i >= s->resources.size()) return -1;
    const Resource& r = s->resources[i];
    if (kind) *kind = unsigned(r.kind);
    if (index) *index = r.index;
    if (sizeBytes) *sizeBytes = r.sizeBytes;
    return 0;
}

int hakios_metal_program_set_vertex_attribute(hakios_metal_program* p, unsigned index, unsigned format, unsigned offset, unsigned bufferIndex) {
    if (index >= kMaxVertexAttributes) {
        failed("vertex attribute " + std::to_string(index) + ": MTLVertexDescriptor's attributes are 0 to 30");
        return -1;
    }
    p->program->program.vertexDescriptor.attributes[index] = VertexAttribute{VertexFormat(format), offset, bufferIndex};
    if (p->rot != nullptr) p->rot->invalidate();
    return 0;
}

int hakios_metal_program_set_vertex_layout(hakios_metal_program* p, unsigned bufferIndex, unsigned stride, unsigned stepFunction, unsigned stepRate) {
    if (bufferIndex >= kMaxVertexBuffers) {
        failed("vertex layout " + std::to_string(bufferIndex) + ": MTLVertexDescriptor's layouts are 0 to 30");
        return -1;
    }
    p->program->program.vertexDescriptor.layouts[bufferIndex] = VertexLayout{stride, VertexStep(stepFunction), stepRate};
    if (p->rot != nullptr) p->rot->invalidate();
    return 0;
}

void hakios_metal_program_set_blend(hakios_metal_program* p, int enabled, unsigned rgbOp, unsigned alphaOp, unsigned srcRgb, unsigned dstRgb,
                                    unsigned srcAlpha, unsigned dstAlpha, unsigned writeMask) {
    hakios_metal_program_set_blend_at(p, 0, enabled, rgbOp, alphaOp, srcRgb, dstRgb, srcAlpha, dstAlpha, writeMask);
}

int hakios_metal_program_set_samples(hakios_metal_program* p, unsigned samples) {
    if (samples != 1 && samples != 2 && samples != 4) {
        failed("rasterSampleCount " + std::to_string(samples) + ": 1, 2 or 4 are served");
        return -1;
    }
    p->program->program.samples = samples;
    if (p->rot != nullptr) p->rot->invalidate();
    return 0;
}

int hakios_metal_program_set_blend_at(hakios_metal_program* p, unsigned index, int enabled, unsigned rgbOp, unsigned alphaOp, unsigned srcRgb,
                                      unsigned dstRgb, unsigned srcAlpha, unsigned dstAlpha, unsigned writeMask) {
    if (index >= kMaxColorOutputs) {
        failed("blend of colour attachment " + std::to_string(index) + ": there are 8, 0 to 7");
        return -1;
    }
    const ColorBlend b{enabled != 0, rgbOp, alphaOp, srcRgb, dstRgb, srcAlpha, dstAlpha, writeMask};
    (index == 0 ? p->program->program.blend : p->program->program.moreBlend[index - 1]) = b;
    if (p->rot != nullptr) p->rot->invalidate();
    return 0;
}

// the C interface's pass as the core's: attachment 0, 1 to 7, the depth attachment and their actions
static RenderPass passOf(const struct hakios_metal_render_pass* pass) {
    RenderPass rp;
    if (pass == nullptr) return rp;
    std::shared_ptr<Texture> tmp;
    rp.color0 = pass->color0 != nullptr ? fastTexRef(pass->color0, tmp).get() : nullptr;
    rp.level = pass->color0_level;
    rp.slice = pass->color0_slice;
    rp.load = LoadAction(pass->load_action);
    rp.store = StoreAction(pass->store_action);
    for (int i = 0; i < 4; i++) rp.clearColor[i] = pass->clear_color[i];
    for (unsigned i = 0; i < kMaxColorOutputs - 1; i++) {
        const auto& m = pass->more[i];
        rp.more[i].texture = m.texture != nullptr ? fastTexRef(m.texture, tmp).get() : nullptr;
        rp.more[i].level = m.level;
        rp.more[i].slice = m.slice;
        rp.more[i].load = LoadAction(m.load_action);
        rp.more[i].store = StoreAction(m.store_action);
        for (int c = 0; c < 4; c++) rp.more[i].clearColor[c] = m.clear_color[c];
    }
    rp.depth = pass->depth != nullptr ? fastTexRef(pass->depth, tmp).get() : nullptr;
    rp.depthLevel = pass->depth_level;
    rp.depthSlice = pass->depth_slice;
    rp.depthLoad = LoadAction(pass->depth_load_action);
    rp.depthStore = StoreAction(pass->depth_store_action);
    rp.clearDepth = pass->clear_depth;
    rp.stencil = pass->stencil != nullptr ? fastTexRef(pass->stencil, tmp).get() : nullptr;
    rp.stencilLoad = LoadAction(pass->stencil_load_action);
    rp.stencilStore = StoreAction(pass->stencil_store_action);
    rp.clearStencil = pass->clear_stencil;
    rp.rotation = uint8_t(pass->rotation > 3 ? 4 : pass->rotation);
    return rp;
}

// (DSP-15) Return a lazily compiled/cached rotated CompiledProgram for rotation 1..3.
static std::shared_ptr<CompiledProgram> programForRotation(hakios_metal_program* p, uint8_t rot, std::string* why) {
    if (rot == 0 || p == nullptr) return p != nullptr ? p->program : nullptr;
    if (rot > 3) {
        *why = "pass rotation " + std::to_string(rot) + ": only 0..3 are served";
        return nullptr;
    }
    if (p->rot == nullptr || p->rot->vsBitcode.empty()) {
        *why = "rotated pass requires program bitcode for vertex epilogue";
        return nullptr;
    }
    ProgramRotCache& rc = *p->rot;
    std::lock_guard<std::mutex> g(rc.lock);
    if (rc.rotated[rot - 1] != nullptr) return rc.rotated[rot - 1];
    std::shared_ptr<CompiledStage> vs = compileStage(rc.vsBitcode.data(), rc.vsBitcode.size(), why, rc.vsConstants, 0, nullptr, rot);
    if (vs == nullptr) return nullptr;
    const Stage& baseFs = p->program->fs->stage;
    const bool fsNeedsRot = baseFs.fragCoordRegid != a6xx::kRegidNone || baseFs.needPixlod != 0 || baseFs.needFullQuad != 0;
    std::shared_ptr<CompiledStage> fs = p->program->fs;
    if (fsNeedsRot) {
        if (rc.fsBitcode.empty()) {
            *why = "rotated pass requires fragment bitcode for frag_coord/derivative lowering";
            return nullptr;
        }
        fs = compileStage(rc.fsBitcode.data(), rc.fsBitcode.size(), why, rc.fsConstants, rc.fsIboBase, rc.hasKnown ? &rc.known : nullptr, rot);
        if (fs == nullptr) return nullptr;
    }
    std::unique_ptr<CompiledProgram> linked = linkProgram(std::move(vs), std::move(fs), PixelFormat(p->color), why);
    if (linked == nullptr) return nullptr;
    const Program& was = p->program->program;
    linked->program.vertexDescriptor = was.vertexDescriptor;
    linked->program.blend = was.blend;
    for (uint32_t i = 0; i + 1 < kMaxColorOutputs; i++) linked->program.moreBlend[i] = was.moreBlend[i];
    linked->program.samples = was.samples;
    rc.rotated[rot - 1] = std::move(linked);
    return rc.rotated[rot - 1];
}

// (GPU-26) Return a lazily compiled/cached CompiledProgram with per-texture YCbCr NIR lowering (+ optional rotation).
static std::shared_ptr<CompiledProgram> programForYcbcr(hakios_metal_program* p, uint8_t rot, const YcbcrLowering& yc, std::string* why) {
    if (p == nullptr || !yc.any()) return programForRotation(p, rot, why);
    if (p->rot == nullptr || p->rot->fsBitcode.empty()) {
        *why = "in-place YCbCr draw requires fragment bitcode for shader lowering";
        return nullptr;
    }
    ProgramRotCache& rc = *p->rot;
    std::lock_guard<std::mutex> g(rc.lock);
    for (const ProgramRotCache::YcVariant& v : rc.ycVariants) {
        if (v.rot == rot && v.yc == yc) return v.prog;
    }
    std::shared_ptr<CompiledStage> vs = p->program->vs;
    if (rot != 0) {
        if (rc.vsBitcode.empty()) {
            *why = "rotated YCbCr pass requires vertex bitcode";
            return nullptr;
        }
        vs = compileStage(rc.vsBitcode.data(), rc.vsBitcode.size(), why, rc.vsConstants, 0, nullptr, rot);
        if (vs == nullptr) return nullptr;
    }
    const Stage& baseFs = p->program->fs->stage;
    const uint8_t fsRot = (rot != 0 && (baseFs.fragCoordRegid != a6xx::kRegidNone || baseFs.needPixlod != 0 || baseFs.needFullQuad != 0)) ? rot : 0;
    std::shared_ptr<CompiledStage> fs = compileStage(rc.fsBitcode.data(), rc.fsBitcode.size(), why, rc.fsConstants, rc.fsIboBase,
                                                     rc.hasKnown ? &rc.known : nullptr, fsRot, &yc);
    if (fs == nullptr) return nullptr;
    std::unique_ptr<CompiledProgram> linked = linkProgram(std::move(vs), std::move(fs), PixelFormat(p->color), why);
    if (linked == nullptr) return nullptr;
    const Program& was = p->program->program;
    linked->program.vertexDescriptor = was.vertexDescriptor;
    linked->program.blend = was.blend;
    for (uint32_t i = 0; i + 1 < kMaxColorOutputs; i++) linked->program.moreBlend[i] = was.moreBlend[i];
    linked->program.samples = was.samples;
    std::shared_ptr<CompiledProgram> out = std::move(linked);
    rc.ycVariants.push_back(ProgramRotCache::YcVariant{rot, yc, out});
    return out;
}


// the pass's texture objects, alive until the GPU is done with them, whatever the caller frees meanwhile
// (ws-hm-plugcpu) HM_PLUG_FAST: the same, each object once a command buffer
static void keepPassAliveOnce(hakios_metal_cb* cb, const struct hakios_metal_render_pass* pass) {
    std::shared_ptr<Texture> tTmp;
    std::shared_ptr<Buffer> bTmp;
    if (pass->color0 != nullptr) cb->cb->keepAliveOnce(fastTexRef(pass->color0, tTmp));
    for (const auto& m : pass->more) {
        if (m.texture != nullptr) cb->cb->keepAliveOnce(fastTexRef(m.texture, tTmp));
    }
    if (pass->depth != nullptr) cb->cb->keepAliveOnce(fastTexRef(pass->depth, tTmp));
    if (pass->visibility != nullptr) cb->cb->keepOnce(fastBufRef(pass->visibility, bTmp));
}

static void keepPassAlive(hakios_metal_cb* cb, const struct hakios_metal_render_pass* pass) {
    if (pass->color0 != nullptr) cb->cb->keepAlive(liveTex(pass->color0));
    for (const auto& m : pass->more) {
        if (m.texture != nullptr) cb->cb->keepAlive(liveTex(m.texture));
    }
    if (pass->depth != nullptr) cb->cb->keepAlive(liveTex(pass->depth));
    if (pass->visibility != nullptr) cb->cb->keep(liveBuf(pass->visibility));   // the result words the draws write
}

int hakios_metal_cb_draw(hakios_metal_cb* cb, hakios_metal_program* p, const struct hakios_metal_render_pass* pass,
                         const struct hakios_metal_viewport* viewport, const struct hakios_metal_scissor* scissor, unsigned primitive,
                         unsigned vertexStart, unsigned vertexCount, unsigned instanceCount, hakios_metal_buffer* const* vsBuffers,
                         const uint64_t* vsOffsets, unsigned vsCount, hakios_metal_buffer* const* fsBuffers, const uint64_t* fsOffsets, unsigned fsCount) {
    return hakios_metal_cb_draw2(cb, p, pass, viewport, scissor, primitive, vertexStart, vertexCount, instanceCount, vsBuffers, vsOffsets, vsCount, fsBuffers,
                                 fsOffsets, fsCount, nullptr, 0, nullptr, 0);
}

namespace {
// the draws of the C interface in one: INDEX_BUFFER non-NULL is an indexed draw
int drawCommon(hakios_metal_cb* cb, hakios_metal_program* p, const struct hakios_metal_render_pass* pass, const struct hakios_metal_viewport* viewport,
               const struct hakios_metal_scissor* scissor, unsigned primitive, unsigned vertexStart, unsigned vertexCount, unsigned instanceCount,
               hakios_metal_buffer* indexBuffer, unsigned indexType, uint64_t indexOffset, int baseVertex, unsigned baseInstance,
               hakios_metal_buffer* const* vsBuffers, const uint64_t* vsOffsets, unsigned vsCount, hakios_metal_buffer* const* fsBuffers,
               const uint64_t* fsOffsets, unsigned fsCount, hakios_metal_texture* const* fsTextures, unsigned fsTextureCount,
               hakios_metal_sampler* const* fsSamplers, unsigned fsSamplerCount) {
    // an indirect draw's words in place of the counts (hakios_metal_cb_set_indirect): taken first, so that this draw
    // alone has them whether it is drawn or refused
    std::shared_ptr<Buffer> indirect = std::move(cb->indirect);
    cb->indirect = nullptr;
    // the two [[buffer(n)]] tables by Metal's index (setVertexBuffer / setFragmentBuffer); render::encode reads what each
    // stage's pushed ranges name and refuses a range with nothing bound by name
    // (ws-hm-plugcpu) HM_PLUG_FAST: into the command buffer's own two tables, emptied (every field as a new one's) with
    // their arrays' memory kept; otherwise new ones, as before
    prof::Scope tDeferDraw(prof::kDeferDraw);
    const bool fast = plugFast();
    Bindings vsOwn, fsOwn;
    std::shared_ptr<Buffer> bTmp;
    std::shared_ptr<Texture> tTmp;
    auto table = [fast, &bTmp](Bindings& b, hakios_metal_buffer* const* buffers, const uint64_t* offsets, unsigned count) {
        if (fast) {
            b.buffers.clear();
            b.textures.clear();
            b.samplers.clear();
            b.privateMemory = PrivateMemory{};
            b.nullMask = 0;
        }
        b.buffers.resize(count);
        for (unsigned i = 0; i < count; i++) {
            if (buffers != nullptr && buffers[i] != nullptr) b.buffers[i] = Binding{fastBufRef(buffers[i], bTmp).get(), offsets != nullptr ? offsets[i] : 0};
            else b.buffers[i] = Binding{};
        }
    };
    const RenderPass rp = passOf(pass);
    std::shared_ptr<CompiledProgram> progOwned;
    const std::shared_ptr<CompiledProgram>* progRef = &p->program;
    if (rp.rotation != 0) {
        std::string whyRot;
        progOwned = programForRotation(p, rp.rotation, &whyRot);
        if (progOwned == nullptr) {
            failed(whyRot);
            cb->cb->refuse(whyRot);
            return -1;
        }
        progRef = &progOwned;
    }
    Bindings& vsb = fast ? cb->scratchVs : vsOwn;
    table(vsb, vsBuffers, vsOffsets, vsCount);
    // the vertex stage's textures and samplers, as hakios_metal_cb_set_vertex_textures left them, and its own constexpr
    // samplers past them, as the fragment stage's below
    for (const auto& t : cb->vsTextures) vsb.textures.push_back(t.get());
    for (const auto& m : cb->vsSamplers) vsb.samplers.push_back(m ? &*m : nullptr);
    for (const auto& [index, sampler] : (*progRef)->vs->inlineSamplers) {
        if (vsb.samplers.size() <= index) vsb.samplers.resize(index + 1, nullptr);
        vsb.samplers[index] = &sampler;
    }
    Bindings& fsb = fast ? cb->scratchFs : fsOwn;
    table(fsb, fsBuffers, fsOffsets, fsCount);
    // the fragment stage's [[texture(n)]] and [[sampler(n)]] by Metal's index (setFragmentTexture / setFragmentSamplerState)
    fsb.textures.resize(fsTextureCount, nullptr);
    for (unsigned i = 0; i < fsTextureCount; i++) {
        if (fsTextures != nullptr && fsTextures[i] != nullptr) fsb.textures[i] = fastTexRef(fsTextures[i], tTmp).get();
    }
    fsb.samplers.resize(fsSamplerCount, nullptr);
    for (unsigned i = 0; i < fsSamplerCount; i++) {
        if (fsSamplers != nullptr && fsSamplers[i] != nullptr) fsb.samplers[i] = &fsSamplers[i]->sampler;
    }
    // the fragment function's own constexpr samplers at the indices the front end gave them (past the API's)
    for (const auto& [index, sampler] : (*progRef)->fs->inlineSamplers) {
        if (fsb.samplers.size() <= index) fsb.samplers.resize(index + 1, nullptr);
        fsb.samplers[index] = &sampler;
    }
    // both stages' argument-buffer members, from what the sets hold, at the indices the front end gave them
    if ((*progRef)->vs->hasArgbufs() || (*progRef)->fs->hasArgbufs()) {
        std::vector<std::shared_ptr<const void>> members;
        std::string whyMembers;
        if (!bindArgumentBuffers((*progRef)->vs->resources, &vsb, &members, &whyMembers) ||
            !bindArgumentBuffers((*progRef)->fs->resources, &fsb, &members, &whyMembers)) {
            failed(whyMembers);
            cb->cb->refuse(whyMembers);
            return -1;
        }
        for (auto& m : members) cb->cb->keepAlive(std::move(m));
    }
    YcbcrLowering yc{};
    std::string whyYc;
    if (prepareYcbcrBindings((*progRef)->fs->stage.k, &fsb, cb->cb.get(), &yc, &whyYc)) {
        progOwned = programForYcbcr(p, rp.rotation, yc, &whyYc);
        if (progOwned == nullptr) {
            failed(whyYc);
            cb->cb->refuse(whyYc);
            return -1;
        }
        progRef = &progOwned;
        for (const auto& [index, sampler] : (*progRef)->fs->inlineSamplers) {
            if (fsb.samplers.size() <= index) fsb.samplers.resize(index + 1, nullptr);
            fsb.samplers[index] = &sampler;
        }
    } else if (!whyYc.empty()) {
        failed(whyYc);
        cb->cb->refuse(whyYc);
        return -1;
    }
    // what MTLRenderCommandEncoder's default viewport covers: the first attachment the pass has, colour before depth
    // (a depth-only pass's is the depth texture)
    const Texture* target = rp.color0;
    uint32_t targetLevel = rp.level;
    for (unsigned i = 0; target == nullptr && i < kMaxColorOutputs - 1; i++) {
        target = rp.more[i].texture;
        targetLevel = rp.more[i].level;
    }
    if (target == nullptr) {
        target = rp.depth;
        targetLevel = rp.depthLevel;
    }
    Draw d;
    d.primitive = Primitive(primitive);
    d.vertexStart = vertexStart;
    d.vertexCount = vertexCount;
    d.instanceCount = instanceCount;
    d.indexBuffer = indexBuffer != nullptr ? fastBufRef(indexBuffer, bTmp).get() : nullptr;
    d.indexType = indexType;
    d.indexOffset = indexOffset;
    d.baseVertex = baseVertex;
    d.baseInstance = baseInstance;
    d.indirect = indirect.get();
    d.indirectOffset = cb->indirectOffset;
    // MTLRenderCommandEncoder's defaults: a viewport over the whole attachment with depth 0..1, no scissor (the whole attachment)
    if (viewport != nullptr) {
        d.viewport = Viewport{viewport->x, viewport->y, viewport->width, viewport->height, viewport->znear, viewport->zfar};
    } else {
        // (the level drawn into: a pass into mip level 1 of a 512 x 512 texture covers 256 x 256)
        const double tw = target != nullptr ? double(target->level(targetLevel).width) : 1.0;
        const double th = target != nullptr ? double(target->level(targetLevel).height) : 1.0;
        const bool quarter = rp.rotation == 1 || rp.rotation == 3;
        d.viewport = Viewport{0, 0, quarter ? th : tw, quarter ? tw : th, 0, 1};
    }
    if (scissor != nullptr) {
        d.scissor = Scissor{scissor->x, scissor->y, scissor->width, scissor->height};
    }
    if (pass != nullptr) {
        for (int i = 0; i < 4; i++) d.blendColor[i] = pass->blend_color[i];
        if (pass->depth_state_set) d.depth = DepthState{pass->depth_compare, pass->depth_write != 0};
        d.cullMode = pass->cull_mode;
        d.depthBias = DepthBias{pass->depth_bias, pass->depth_slope_scale, pass->depth_bias_clamp};   // (redfin hm-int5)
        d.winding = pass->winding;
        if (pass->stencil_state_set) {
            auto face = [](const hakios_metal_render_pass::hakios_metal_stencil_face& f) {
                return StencilFace{f.compare, f.stencil_fail, f.depth_fail, f.pass, f.read_mask, f.write_mask};
            };
            d.stencil.enabled = true;
            d.stencil.front = face(pass->stencil_front);
            d.stencil.back = face(pass->stencil_back);
            d.stencil.frontReference = pass->stencil_front_reference;
            d.stencil.backReference = pass->stencil_back_reference;
        }
        if (pass->visibility_mode != 0) {
            d.visibility = pass->visibility != nullptr ? fastBufRef(pass->visibility, bTmp).get() : nullptr;
            d.visibilityMode = pass->visibility_mode;
            d.visibilityOffset = pass->visibility_offset;
            d.visibilityReset = pass->visibility_reset != 0;
        }
    }
    {
        prof::Scope tCore(prof::kDeferCoreDraw);
        if (!cb->cb->draw((*progRef)->program, rp, d, vsb, fsb)) {
            failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
            return -1;
        }
    }
    if (fast) {   // (ws-hm-plugcpu) what follows, each object once a command buffer
        for (unsigned i = 0; i < vsCount; i++) if (vsBuffers != nullptr && vsBuffers[i] != nullptr) cb->cb->keepOnce(fastBufRef(vsBuffers[i], bTmp));
        for (unsigned i = 0; i < fsCount; i++) if (fsBuffers != nullptr && fsBuffers[i] != nullptr) cb->cb->keepOnce(fastBufRef(fsBuffers[i], bTmp));
        if (target != nullptr) cb->cb->keepOnce(target->buffer());
        keepPassAliveOnce(cb, pass);
        cb->cb->keepAliveOnce(*progRef);
        for (unsigned i = 0; i < fsTextureCount; i++) {
            if (fsTextures != nullptr && fsTextures[i] != nullptr) cb->cb->keepAliveOnce(fastTexRef(fsTextures[i], tTmp));
        }
        for (const auto& t : cb->vsTextures) {
            if (t != nullptr) cb->cb->keepAliveOnce(t);
        }
        if (indirect != nullptr) cb->cb->keep(indirect);
        return 0;
    }
    // the bound buffers live until the GPU has read them, whatever the caller frees meanwhile
    for (unsigned i = 0; i < vsCount; i++) if (vsBuffers != nullptr && vsBuffers[i] != nullptr) cb->cb->keep(liveBuf(vsBuffers[i]));
    for (unsigned i = 0; i < fsCount; i++) if (fsBuffers != nullptr && fsBuffers[i] != nullptr) cb->cb->keep(liveBuf(fsBuffers[i]));
    // the target's memory and object, and the program's words, live until the GPU is done, whatever the caller frees meanwhile
    if (target != nullptr) cb->cb->keep(target->buffer());
    keepPassAlive(cb, pass);
    cb->cb->keepAlive(*progRef);
    for (unsigned i = 0; i < fsTextureCount; i++) {
        if (fsTextures != nullptr && fsTextures[i] != nullptr) cb->cb->keepAlive(liveTex(fsTextures[i]));   // the draw keeps the memory already
    }
    for (const auto& t : cb->vsTextures) {
        if (t != nullptr) cb->cb->keepAlive(t);
    }
    if (indirect != nullptr) cb->cb->keep(indirect);   // the CP reads the draw's words out of it as it runs
    return 0;
}
}  // namespace

namespace {
struct VsTexPost {   // (redfin hm-perf) HM_DEFER_POOL
    Handles<hakios_metal_texture> t;
    Handles<hakios_metal_sampler> m;
    unsigned textureCount = 0, samplerCount = 0;
    void release() {
        t.release();
        m.release();
    }
};
PostPool<VsTexPost>& gVsTexPool = *new PostPool<VsTexPost>;   // (never destroyed: a queue's thread may put one back at exit)
}  // namespace

void hakios_metal_cb_set_vertex_textures(hakios_metal_cb* cb, hakios_metal_texture* const* textures, unsigned textureCount,
                                         hakios_metal_sampler* const* samplers, unsigned samplerCount) {
    if (deferring(cb)) {
        if (deferOptOn()) {
            if (textureCount == 0 && samplerCount == 0 && !cb->postedVsTexNonEmpty) return;
            cb->postedVsTexNonEmpty = (textureCount != 0 || samplerCount != 0);
        }
        markPosted(cb);
        if (deferPoolOn()) {
            VsTexPost* j = gVsTexPool.get();
            j->t.take(textures, textureCount);
            j->m.take(samplers, samplerCount);
            j->textureCount = textureCount, j->samplerCount = samplerCount;
            return cb->deferrer->post(cb->pending, [cb, j] {
                prof::Scope tVs(prof::kDeferVsTex);
                hakios_metal_cb_set_vertex_textures(cb, j->t.get(), j->textureCount, j->m.get(), j->samplerCount);
                gVsTexPool.put(j);
            });
        }
        auto t = std::make_shared<Handles<hakios_metal_texture>>();
        auto m = std::make_shared<Handles<hakios_metal_sampler>>();
        t->take(textures, textureCount);
        m->take(samplers, samplerCount);
        return cb->deferrer->post(cb->pending, [cb, t, m, textureCount, samplerCount] {
            prof::Scope tVs(prof::kDeferVsTex);
            hakios_metal_cb_set_vertex_textures(cb, t->get(), textureCount, m->get(), samplerCount);
        });
    }
    if (textureCount == 0 && samplerCount == 0 && cb->vsTextures.empty() && cb->vsSamplers.empty()) return;
    cb->vsTextures.assign(textureCount, nullptr);
    for (unsigned i = 0; i < textureCount; i++) {
        if (textures != nullptr && textures[i] != nullptr) cb->vsTextures[i] = liveTex(textures[i]);
    }
    cb->vsSamplers.assign(samplerCount, std::nullopt);
    for (unsigned i = 0; i < samplerCount; i++) {
        if (samplers != nullptr && samplers[i] != nullptr) cb->vsSamplers[i] = samplers[i]->sampler;
    }
}

namespace {
// a draw's arguments as the C interface takes them, copied (deferred recording)
struct DrawCopy {
    hakios_metal_program program;
    PassCopy pass;
    std::optional<hakios_metal_viewport> viewport;
    std::optional<hakios_metal_scissor> scissor;
    Handles<hakios_metal_buffer> vs, fs;
    std::vector<uint64_t> vsOffsets, fsOffsets;
    const uint64_t *vsOffsetsGiven = nullptr, *fsOffsetsGiven = nullptr;
    Handles<hakios_metal_texture> fsTextures;
    Handles<hakios_metal_sampler> fsSamplers;
    hakios_metal_buffer index;
    void take(hakios_metal_program* p, const struct hakios_metal_render_pass* rp, const struct hakios_metal_viewport* v,
              const struct hakios_metal_scissor* sc, hakios_metal_buffer* const* vsb, const uint64_t* vso, unsigned vsn,
              hakios_metal_buffer* const* fsb, const uint64_t* fso, unsigned fsn, hakios_metal_texture* const* fst, unsigned fstn,
              hakios_metal_sampler* const* fss, unsigned fssn) {
        program = *p;
        pass.take(rp);
        if (v != nullptr) viewport = *v;
        if (sc != nullptr) scissor = *sc;
        if (v == nullptr) viewport.reset();   // (redfin hm-perf: a reused copy)
        if (sc == nullptr) scissor.reset();
        vs.take(vsb, vsn);
        fs.take(fsb, fsn);
        copyInto(vsOffsets, vso, vsn);
        copyInto(fsOffsets, fso, fsn);
        vsOffsetsGiven = vso;
        fsOffsetsGiven = fso;
        fsTextures.take(fst, fstn);
        fsSamplers.take(fss, fssn);
    }
    const hakios_metal_viewport* vp() const { return viewport ? &*viewport : nullptr; }
    const hakios_metal_scissor* sc() const { return scissor ? &*scissor : nullptr; }
    const uint64_t* vso() const { return ptrOf(vsOffsets, vsOffsetsGiven); }
    const uint64_t* fso() const { return ptrOf(fsOffsets, fsOffsetsGiven); }
    void release() {   // (redfin hm-perf) HM_DEFER_POOL: the references let go, the vectors' storage kept
        program = hakios_metal_program{};
        pass.release();
        vs.release();
        fs.release();
        fsTextures.release();
        fsSamplers.release();
        index = hakios_metal_buffer{};
    }
};
// (redfin hm-perf) HM_DEFER_POOL: a posted draw (draw2 / draw3 / draw_indexed) with its own numbers
struct DrawPost {
    DrawCopy c;
    unsigned primitive = 0, vertexStart = 0, vertexCount = 0, instanceCount = 0, baseInstance = 0, vsCount = 0, fsCount = 0, fsTextureCount = 0,
             fsSamplerCount = 0, indexCount = 0, indexType = 0;
    uint64_t indexOffset = 0;
    int baseVertex = 0;
    void release() { c.release(); }
};
PostPool<DrawPost>& gDrawPool = *new PostPool<DrawPost>;   // (never destroyed: a queue's thread may put one back at exit)
DrawPost* drawPost(hakios_metal_program* p, const struct hakios_metal_render_pass* pass, const struct hakios_metal_viewport* viewport,
                   const struct hakios_metal_scissor* scissor, unsigned primitive, unsigned instanceCount, hakios_metal_buffer* const* vsBuffers,
                   const uint64_t* vsOffsets, unsigned vsCount, hakios_metal_buffer* const* fsBuffers, const uint64_t* fsOffsets, unsigned fsCount,
                   hakios_metal_texture* const* fsTextures, unsigned fsTextureCount, hakios_metal_sampler* const* fsSamplers, unsigned fsSamplerCount) {
    DrawPost* j = gDrawPool.get();
    j->c.take(p, pass, viewport, scissor, vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
    j->primitive = primitive, j->instanceCount = instanceCount, j->vsCount = vsCount, j->fsCount = fsCount, j->fsTextureCount = fsTextureCount,
    j->fsSamplerCount = fsSamplerCount;
    return j;
}
}  // namespace

int hakios_metal_cb_draw2(hakios_metal_cb* cb, hakios_metal_program* p, const struct hakios_metal_render_pass* pass,
                          const struct hakios_metal_viewport* viewport, const struct hakios_metal_scissor* scissor, unsigned primitive,
                          unsigned vertexStart, unsigned vertexCount, unsigned instanceCount, hakios_metal_buffer* const* vsBuffers,
                          const uint64_t* vsOffsets, unsigned vsCount, hakios_metal_buffer* const* fsBuffers, const uint64_t* fsOffsets, unsigned fsCount,
                          hakios_metal_texture* const* fsTextures, unsigned fsTextureCount, hakios_metal_sampler* const* fsSamplers,
                          unsigned fsSamplerCount) {
    if (deferring(cb) && deferPoolOn()) {
        DrawPost* j = drawPost(p, pass, viewport, scissor, primitive, instanceCount, vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures,
                               fsTextureCount, fsSamplers, fsSamplerCount);
        j->vertexStart = vertexStart, j->vertexCount = vertexCount;
        markPosted(cb);
        cb->deferrer->postDraw(cb->pending, Deferrer::kDraw2, cb, j);
        return 0;
    }
    if (deferring(cb)) {
        auto c = std::make_shared<DrawCopy>();
        c->take(p, pass, viewport, scissor, vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
        cb->deferrer->post(cb->pending, [=] {
            refusedThere(cb, hakios_metal_cb_draw2(cb, &c->program, c->pass.get(), c->vp(), c->sc(), primitive, vertexStart, vertexCount, instanceCount,
                                                   c->vs.get(), c->vso(), vsCount, c->fs.get(), c->fso(), fsCount, c->fsTextures.get(), fsTextureCount,
                                                   c->fsSamplers.get(), fsSamplerCount));
        });
        return 0;
    }
    return drawCommon(cb, p, pass, viewport, scissor, primitive, vertexStart, vertexCount, instanceCount, nullptr, 0, 0, 0, 0, vsBuffers, vsOffsets, vsCount,
                      fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
}

int hakios_metal_cb_draw3(hakios_metal_cb* cb, hakios_metal_program* p, const struct hakios_metal_render_pass* pass,
                          const struct hakios_metal_viewport* viewport, const struct hakios_metal_scissor* scissor, unsigned primitive,
                          unsigned vertexStart, unsigned vertexCount, unsigned instanceCount, unsigned baseInstance, hakios_metal_buffer* const* vsBuffers,
                          const uint64_t* vsOffsets, unsigned vsCount, hakios_metal_buffer* const* fsBuffers, const uint64_t* fsOffsets, unsigned fsCount,
                          hakios_metal_texture* const* fsTextures, unsigned fsTextureCount, hakios_metal_sampler* const* fsSamplers,
                          unsigned fsSamplerCount) {
    if (deferring(cb) && deferPoolOn()) {
        DrawPost* j = drawPost(p, pass, viewport, scissor, primitive, instanceCount, vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures,
                               fsTextureCount, fsSamplers, fsSamplerCount);
        j->vertexStart = vertexStart, j->vertexCount = vertexCount, j->baseInstance = baseInstance;
        markPosted(cb);
        cb->deferrer->postDraw(cb->pending, Deferrer::kDraw3, cb, j);
        return 0;
    }
    if (deferring(cb)) {
        auto c = std::make_shared<DrawCopy>();
        c->take(p, pass, viewport, scissor, vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
        cb->deferrer->post(cb->pending, [=] {
            refusedThere(cb, hakios_metal_cb_draw3(cb, &c->program, c->pass.get(), c->vp(), c->sc(), primitive, vertexStart, vertexCount, instanceCount,
                                                   baseInstance, c->vs.get(), c->vso(), vsCount, c->fs.get(), c->fso(), fsCount, c->fsTextures.get(),
                                                   fsTextureCount, c->fsSamplers.get(), fsSamplerCount));
        });
        return 0;
    }
    return drawCommon(cb, p, pass, viewport, scissor, primitive, vertexStart, vertexCount, instanceCount, nullptr, 0, 0, 0, baseInstance, vsBuffers, vsOffsets,
                      vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
}

int hakios_metal_cb_draw_indexed(hakios_metal_cb* cb, hakios_metal_program* p, const struct hakios_metal_render_pass* pass,
                                 const struct hakios_metal_viewport* viewport, const struct hakios_metal_scissor* scissor, unsigned primitive,
                                 unsigned indexCount, unsigned indexType, hakios_metal_buffer* indexBuffer, uint64_t indexOffset, unsigned instanceCount,
                                 int baseVertex, unsigned baseInstance, hakios_metal_buffer* const* vsBuffers, const uint64_t* vsOffsets, unsigned vsCount,
                                 hakios_metal_buffer* const* fsBuffers, const uint64_t* fsOffsets, unsigned fsCount, hakios_metal_texture* const* fsTextures,
                                 unsigned fsTextureCount, hakios_metal_sampler* const* fsSamplers, unsigned fsSamplerCount) {
    if (deferring(cb) && indexBuffer == nullptr) {
        // (upstream d7170b7f) refused on the recording thread, in its place among the jobs: here it would write the
        // command buffer's error while that thread records into the same buffer
        cb->deferrer->post(cb->pending, [cb] { cb->cb->refuse("an indexed draw with no index buffer"); });
        failed("an indexed draw with no index buffer");
        return -1;
    }
    if (deferring(cb) && indexBuffer != nullptr && deferPoolOn()) {
        DrawPost* j = drawPost(p, pass, viewport, scissor, primitive, instanceCount, vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures,
                               fsTextureCount, fsSamplers, fsSamplerCount);
        j->c.index = snapshotBuf(indexBuffer);
        j->indexCount = indexCount, j->indexType = indexType, j->indexOffset = indexOffset, j->baseVertex = baseVertex, j->baseInstance = baseInstance;
        markPosted(cb);
        cb->deferrer->postDraw(cb->pending, Deferrer::kDrawIdx, cb, j);
        return 0;
    }
    if (deferring(cb) && indexBuffer != nullptr) {
        auto c = std::make_shared<DrawCopy>();
        c->take(p, pass, viewport, scissor, vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
        c->index = snapshotBuf(indexBuffer);
        cb->deferrer->post(cb->pending, [=] {
            refusedThere(cb, hakios_metal_cb_draw_indexed(cb, &c->program, c->pass.get(), c->vp(), c->sc(), primitive, indexCount, indexType, &c->index,
                                                          indexOffset, instanceCount, baseVertex, baseInstance, c->vs.get(), c->vso(), vsCount,
                                                          c->fs.get(), c->fso(), fsCount, c->fsTextures.get(), fsTextureCount, c->fsSamplers.get(),
                                                          fsSamplerCount));
        });
        return 0;
    }
    if (indexBuffer == nullptr) {
        failed("an indexed draw with no index buffer");
        cb->cb->refuse("an indexed draw with no index buffer");
        return -1;
    }
    int r = drawCommon(cb, p, pass, viewport, scissor, primitive, 0, indexCount, instanceCount, indexBuffer, indexType, indexOffset, baseVertex, baseInstance,
                       vsBuffers, vsOffsets, vsCount, fsBuffers, fsOffsets, fsCount, fsTextures, fsTextureCount, fsSamplers, fsSamplerCount);
    if (r == 0 && plugFast()) { std::shared_ptr<Buffer> ibTmp; cb->cb->keepOnce(fastBufRef(indexBuffer, ibTmp)); }   // (ws-hm-plugcpu)
    else if (r == 0) cb->cb->keep(liveBuf(indexBuffer));   // the indices live until the GPU has read them, whatever the caller frees
    return r;
}

int hakios_metal_cb_clear(hakios_metal_cb* cb, const struct hakios_metal_render_pass* pass) {
    // (upstream d7170b7f) no pass is posted too: a clear refused records into the buffer on the recording thread
    if (deferring(cb)) {
        auto c = std::make_shared<PassCopy>();
        c->take(pass);
        markPosted(cb);
        cb->deferrer->post(cb->pending, [cb, c] { refusedThere(cb, hakios_metal_cb_clear(cb, c->get())); });
        return 0;
    }
    if (!cb->cb->clear(passOf(pass))) {
        failed(cb->cb->error().empty() ? cb->cb->lastSkipped() : cb->cb->error());
        return -1;
    }
    keepPassAlive(cb, pass);
    return 0;
}

void hakios_metal_cb_encoder_end(hakios_metal_cb* cb) {   // (redfin memless)
    if (cb == nullptr) return;
    if (deferring(cb)) {
        markPosted(cb);
        return cb->deferrer->postEncoderEnd(cb->pending, cb);
    }
    cb->cb->encoderEnd();
}

void hakios_metal_cb_fail(hakios_metal_cb* cb, const char* why) {
    if (deferring(cb)) {
        std::string w = why != nullptr ? why : "refused";
        return cb->deferrer->post(cb->pending, [cb, w] { cb->cb->refuse(w); });
    }
    cb->cb->refuse(why != nullptr ? why : "refused");
}

extern "C++" {
namespace {
void runDeferredDraw(uint8_t kind, hakios_metal_cb* cb, DrawPost* j) {
    DrawCopy* c = &j->c;
    if (kind == Deferrer::kDraw3) {
        refusedThere(cb, hakios_metal_cb_draw3(cb, &c->program, c->pass.get(), c->vp(), c->sc(), j->primitive, j->vertexStart, j->vertexCount,
                                               j->instanceCount, j->baseInstance, c->vs.get(), c->vso(), j->vsCount, c->fs.get(), c->fso(), j->fsCount,
                                               c->fsTextures.get(), j->fsTextureCount, c->fsSamplers.get(), j->fsSamplerCount));
    } else if (kind == Deferrer::kDraw2) {
        refusedThere(cb, hakios_metal_cb_draw2(cb, &c->program, c->pass.get(), c->vp(), c->sc(), j->primitive, j->vertexStart, j->vertexCount,
                                               j->instanceCount, c->vs.get(), c->vso(), j->vsCount, c->fs.get(), c->fso(), j->fsCount,
                                               c->fsTextures.get(), j->fsTextureCount, c->fsSamplers.get(), j->fsSamplerCount));
    } else {
        refusedThere(cb, hakios_metal_cb_draw_indexed(cb, &c->program, c->pass.get(), c->vp(), c->sc(), j->primitive, j->indexCount, j->indexType,
                                                      &c->index, j->indexOffset, j->instanceCount, j->baseVertex, j->baseInstance, c->vs.get(),
                                                      c->vso(), j->vsCount, c->fs.get(), c->fso(), j->fsCount, c->fsTextures.get(), j->fsTextureCount,
                                                      c->fsSamplers.get(), j->fsSamplerCount));
    }
}
void runDeferredEncoderEnd(hakios_metal_cb* cb) { cb->cb->encoderEnd(); }
void runDeferredCommit(hakios_metal_cb* cb, void (*callback)(hakios_metal_cb*, void*), void* context) {
    hakios_metal_cb_commit(cb, callback, context);
}
void recycleDeferredDraws(std::vector<DrawPost*>& v) { gDrawPool.putBatch(v); }
void recycleDeferredDrawNow(DrawPost* j) { gDrawPool.put(j); }
}  // namespace
}  // extern "C++"

void hakios_metal_cb_commit(hakios_metal_cb* cb, void (*callback)(hakios_metal_cb*, void*), void* context) {
    if (deferring(cb)) {
        markPosted(cb, true);
        return cb->deferrer->postCommit(cb->pending, cb, callback, context);
    }
    if (callback != nullptr) {
        cb->cb->addCompletedHandler([cb, callback, context](CommandBuffer&) { callback(cb, context); });
    }
    cb->cb->commit();
}

void hakios_metal_cb_wait(hakios_metal_cb* cb) {
    syncOne(cb);
    cb->cb->waitUntilCompleted();
}

enum hakios_metal_status hakios_metal_cb_status(hakios_metal_cb* cb) {
    syncOne(cb);
    return static_cast<enum hakios_metal_status>(cb->cb->status());
}

const char* hakios_metal_cb_error(hakios_metal_cb* cb) {
    syncOne(cb);
    return cb->cb->error().c_str();
}
int64_t hakios_metal_cb_gpu_nanoseconds(hakios_metal_cb* cb) {
    syncOne(cb);
    return cb->cb->gpuNanoseconds();
}
void hakios_metal_cb_gpu_split(hakios_metal_cb* cb, int64_t* queued, int64_t* running) {
    syncOne(cb);
    if (queued != nullptr) *queued = cb->cb->queuedNanoseconds();
    if (running != nullptr) *running = cb->cb->runningNanoseconds();
}
int hakios_metal_cb_sync_counts(hakios_metal_cb* cb, unsigned long long* out, int n) {
    syncOne(cb);
    const CommandBuffer& c = *cb->cb;
    const render::SyncCensus& s = c.syncCensus();
    const CommandBuffer::Counts& k = c.counts();
    const unsigned long long v[28] = {(unsigned long long)std::max<int64_t>(0, c.gpuStampedNanoseconds()),
                                      (unsigned long long)std::max<int64_t>(0, c.preGpuNanoseconds()),
                                      s.words, s.registerWords, s.wfis, s.ccuColorFlushes, s.ccuDepthFlushes, s.cacheFlushes, s.waits,
                                      s.cacheInvalidates, s.ccuInvalidates, s.memcpyWords, k.tailsSkipped, k.barriers, k.invalidates,
                                      k.lazyTails, k.headsCarried, k.storeMerges, k.cpCopies, k.cpCopyBytes, k.passes, k.draws, s.blits,
                                      s.markers, k.ubwcPasses, k.ubwcGmemPasses, k.ubwcCopies, k.ubwcSwitches};
    if (out == nullptr || n <= 0) return 0;
    const int m = std::min(n, 28);
    for (int i = 0; i < m; i++) out[i] = v[i];
    return m;
}

int hakios_metal_cb_submit_times(hakios_metal_cb* cb, int64_t* committed_ns, int64_t* kernel_in_ns, int64_t* kernel_out_ns) {
    syncOne(cb);
    const CommandBuffer& c = *cb->cb;
    if (committed_ns != nullptr) *committed_ns = c.committedNs();
    if (kernel_in_ns != nullptr) *kernel_in_ns = c.kernelInNs();
    if (kernel_out_ns != nullptr) *kernel_out_ns = c.kernelOutNs();
    return c.kernelOutNs() != 0 ? 0 : -1;
}

// (ws-hm-perf) HM_PERF
unsigned hakios_metal_perf(void) { return hakios::metal::perf::bits(); }
void hakios_metal_cb_perf_begin(hakios_metal_cb* cb, unsigned kind) {
    namespace perf = hakios::metal::perf;
    if (cb == nullptr || !perf::on(perf::kTimestamps | perf::kPasses | perf::kCounters)) return;
    if (deferring(cb)) return cb->deferrer->post(cb->pending, [cb, kind] { cb->cb->perfBegin(kind); });
    cb->cb->perfBegin(kind);
}
void hakios_metal_cb_perf_end(hakios_metal_cb* cb, const char* label) {
    namespace perf = hakios::metal::perf;
    if (cb == nullptr || !perf::on(perf::kTimestamps | perf::kPasses | perf::kCounters)) return;
    if (deferring(cb)) {
        std::string l = label != nullptr ? label : "";
        return cb->deferrer->post(cb->pending, [cb, l] { cb->cb->perfEnd(l.c_str()); });
    }
    cb->cb->perfEnd(label);
}

int hakios_metal_cb_gpu_times(hakios_metal_cb* cb, int64_t* start_ns, int64_t* end_ns) {
    syncOne(cb);
    int64_t s = 0, e = 0;
    if (!cb->cb->gpuTimes(&s, &e)) return -1;
    *start_ns = s - cb->cb->committedNs();
    *end_ns = e - cb->cb->committedNs();
    return 0;
}

}  // extern "C"

// (ws-hm-plugcpu) for the host tests: HM_PLUG_FAST as if set (1), unset (0), or read again from the environment (-1);
// the words a C command buffer recorded so far; how many objects its buffer keeps
namespace hakios::metal {
void cApiPlugFastForTesting(int on) { plugFastSet.store(on, std::memory_order_relaxed); }
void cApiDeferPoolForTesting(int on) { gDeferPoolSet.store(on, std::memory_order_relaxed); }   // (redfin hm-perf) HM_DEFER_POOL
void cApiDeferOptForTesting(int on) { gDeferOptSet.store(on, std::memory_order_relaxed); }     // (GPU-31) HM_DEFER_OPT
std::vector<uint32_t> cApiStreamForTesting(hakios_metal_cb* cb) {
    syncAll(cb);
    return cb->cb->streamForTesting();
}
size_t cApiKeptForTesting(hakios_metal_cb* cb) {
    syncAll(cb);
    return cb->cb->keptCountForTesting();
}
}  // namespace hakios::metal
