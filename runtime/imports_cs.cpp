// imports_cs.cpp - the import command stream (see imports_cs.h).
//
// One producer (whichever guest thread holds the baton: only it dispatches imports) and one
// consumer (the worker). The queue is a byte ring: each entry is a header, the call's stack
// arguments and the copied bytes of its pointer argument. The worker runs an entry's shim on its
// own X86 whose stack is a scratch block of guest memory, laid out as the call's frame with the
// pointer argument rewritten to the copy, so the shim reads its arguments as usual.
#include "imports_cs.h"

#include "imports.h"
#include "guest.h"
#include "memory.h"
#include "../platform/ab_phase.h"
#include "../platform/os.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

constexpr size_t RING_BYTES = 8u << 20;
constexpr uint32_t MAX_ARGS = 12;
constexpr uint32_t SCRATCH_BYTES = 64u << 10;
constexpr uint32_t COPY_AT = 64; // offset of the copied bytes in the scratch frame
constexpr uint32_t MAX_COPY = SCRATCH_BYTES - COPY_AT;

struct Header {
    void (*fn)(X86 *); // null: a wrap marker, skip to the ring's start
    uint32_t size;     // whole entry, 8-aligned
    uint8_t argc;      // stack arguments
    int8_t ptr_arg;    // argument rewritten to the copy, or -1
    uint16_t pad;
    uint32_t copy_len;
    uint32_t args[MAX_ARGS];
};

std::vector<ImportDeferSpec> &specs() {
    static auto *v = new std::vector<ImportDeferSpec>();
    return *v;
}
std::unordered_map<std::string, int> &spec_index() {
    static auto *m = new std::unordered_map<std::string, int>();
    return *m;
}

uint8_t *g_ring = nullptr;
std::atomic<uint64_t> g_head{0}; // consumed (run) bytes
std::atomic<uint64_t> g_tail{0}; // produced bytes
uint32_t g_scratch = 0;          // guest block the worker builds frames in
std::thread *g_worker = nullptr;
// Never destroyed: the worker is still parked on them when the process exits, and glibc's
// pthread_cond_destroy, run by the exit handlers, waits for its waiters, so a program
// returning from main after the stream started would hang there.
std::mutex &g_m = *new std::mutex;
// The worker sleeps here when the ring is empty.
std::condition_variable &g_cv = *new std::condition_variable;
// A drain sleeps here.
std::condition_variable &g_idle_cv = *new std::condition_variable;
std::atomic<bool> g_sleeping{false};
std::atomic<int> g_draining{0}; // threads waiting for the worker to empty the ring
void (*g_drain_hook)() = nullptr;
thread_local bool t_worker = false;

bool enabled_by_env() {
    static const bool on = [] {
        const char *e = recomp_env("CS"); // on unless RECOMP_CS=0
        return !(e && *e == '0');
    }();
    return on;
}

// How long the worker spins for more work before it sleeps, and a drain spins for the worker
// before it sleeps: about what one sleep and wake-up costs (tens of microseconds), so a gap
// shorter than that never pays for one on either side, and a longer one costs at most about
// twice the ideal. Timed, not counted, so it does not shrink on a faster core.
// RECOMP_CS_SPIN_US=<n> sets it for a run (0: sleep at once).
uint64_t spin_ns() {
    static const uint64_t ns = [] {
        const char *e = recomp_env("CS_SPIN_US");
        return (e && *e ? strtoull(e, nullptr, 10) : 50ull) * 1000ull;
    }();
    return ns;
}

inline void cpu_relax() {
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

// Spins until done() or spin_ns() has passed; true when done.
template <typename Done> bool spin_until(Done done) {
    const uint64_t limit = spin_ns();
    if (!limit)
        return done();
    const uint64_t until = os_monotonic_ns() + limit;
    for (uint32_t spin = 1;; ++spin) {
        if (done())
            return true;
        cpu_relax();
        if ((spin & 63) == 0 && os_monotonic_ns() >= until)
            return done();
    }
}

void run_entry(const Header &h, const uint8_t *copy) {
    // The frame: a return address the shim never uses, the arguments, the copy.
    wr32(g_scratch, 0);
    for (uint32_t i = 0; i < h.argc && i < MAX_ARGS; ++i)
        wr32(g_scratch + 4 + 4 * i, h.args[i]);
    if (h.ptr_arg >= 0 && h.copy_len) {
        if (uint8_t *dst = gm_ptr(g_scratch + COPY_AT))
            memcpy(dst, copy, h.copy_len);
        wr32(g_scratch + 4 + 4 * (uint32_t)h.ptr_arg, g_scratch + COPY_AT);
    }
    static thread_local X86 cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.r[R_ESP] = g_scratch;
    cpu.eflags_misc = 0x202;
    cpu.fpu_tag = 0xffff;
    h.fn(&cpu);
}

void worker_main() {
    t_worker = true;
    os_thread_prefer_performance();
    uint64_t head = g_head.load(std::memory_order_relaxed);
    for (;;) {
        uint64_t tail = g_tail.load(std::memory_order_acquire);
        if (head == tail) {
            if (g_draining.load(std::memory_order_seq_cst) > 0) {
                std::lock_guard<std::mutex> lock(g_m);
                g_idle_cv.notify_all();
            }
            // A spin first: a frame's calls come in bursts.
            spin_until([&] { return (tail = g_tail.load(std::memory_order_acquire)) != head; });
            if (head == tail) {
                std::unique_lock<std::mutex> lock(g_m);
                g_sleeping.store(true, std::memory_order_seq_cst);
                g_cv.wait(lock, [&] { return g_tail.load(std::memory_order_acquire) != head; });
                g_sleeping.store(false, std::memory_order_relaxed);
                continue;
            }
        }
        while (head != tail) {
            const Header *h = (const Header *)(g_ring + (head % RING_BYTES));
            if (h->fn)
                run_entry(*h, (const uint8_t *)(h + 1));
            head += h->size;
            g_head.store(head, std::memory_order_seq_cst);
        }
    }
}

void start() {
    // Slack of one Header past the end: an entry that does not fit before the end leaves a wrap
    // marker (fn, size) where it would have gone, and that gap can be as small as 8 bytes (every
    // entry is 8-aligned), less than the marker itself.
    g_ring = new uint8_t[RING_BYTES + sizeof(Header)];
    g_scratch = heap_alloc(SCRATCH_BYTES, true, 16);
    g_worker = new std::thread(worker_main);
    LOGW("imports: command stream on: deferrable shims run on their own thread (RECOMP_CS=0 turns "
         "it off)");
}

} // namespace

void imports_cs_register(const ImportDeferSpec *list, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        spec_index()[list[i].name] = (int)specs().size();
        specs().push_back(list[i]);
    }
}
namespace {
std::unordered_map<std::string, bool> &independent_names() {
    static auto *m = new std::unordered_map<std::string, bool>();
    return *m;
}
} // namespace
void imports_cs_register_independent(const char *const *names, size_t count) {
    for (size_t i = 0; i < count; ++i)
        independent_names()[names[i]] = true;
}
bool imports_cs_independent(const char *name) {
    return independent_names().count(name ? name : "") != 0;
}
void imports_cs_set_drain_hook(void (*fn)()) {
    g_drain_hook = fn;
}
bool imports_cs_on_worker() {
    return t_worker;
}
int imports_cs_spec_of(const char *name) {
    auto it = spec_index().find(name ? name : "");
    return it == spec_index().end() ? -1 : it->second;
}
bool imports_cs_active() {
    return enabled_by_env() && !recomp_ab::old(recomp_ab::CS);
}

bool imports_cs_defer(X86 *c, int spec, void (*fn)(X86 *), uint8_t argc) {
    if (spec < 0 || (size_t)spec >= specs().size() || !fn || argc > MAX_ARGS)
        return false;
    const ImportDeferSpec &s = specs()[(size_t)spec];
    uint32_t args[MAX_ARGS];
    for (uint32_t i = 0; i < argc; ++i)
        args[i] = arg(c, (int)i);
    if (s.handle_arg >= 0 && (s.handle_arg >= argc || args[s.handle_arg] < 0xF0000000u))
        return false;
    uint32_t copy_len = 0;
    if (s.ptr_arg >= 0) {
        if (s.ptr_arg >= argc)
            return false;
        uint64_t n = s.count_arg < 0 ? 1 : (s.count_arg < argc ? args[s.count_arg] : ~0u);
        uint64_t bytes = s.size_fn ? (uint64_t)s.size_fn(args) : n * s.unit;
        if (args[s.ptr_arg] && bytes) {
            if (bytes > MAX_COPY || !gm_valid(args[s.ptr_arg], (uint32_t)bytes))
                return false;
            copy_len = (uint32_t)bytes;
        }
    }
    if (!g_worker)
        start();
    if (!g_scratch)
        return false;
    if (s.pre && !s.pre(c))
        return false;
    if (s.deferred)
        fn = s.deferred;
    const uint32_t size = (uint32_t)((sizeof(Header) + copy_len + 7) & ~size_t(7));
    uint64_t tail = g_tail.load(std::memory_order_relaxed);
    size_t at = tail % RING_BYTES;
    const size_t wrap = RING_BYTES - at < size ? RING_BYTES - at : 0;
    // Room for the entry (and a wrap marker before it).
    while (tail + wrap + size - g_head.load(std::memory_order_acquire) > RING_BYTES)
        std::this_thread::yield();
    if (wrap) {
        Header *m = (Header *)(g_ring + at);
        m->fn = nullptr;
        m->size = (uint32_t)wrap;
        tail += wrap;
        at = 0;
    }
    Header *h = (Header *)(g_ring + at);
    h->fn = fn;
    h->size = size;
    h->argc = argc;
    h->ptr_arg = s.ptr_arg;
    h->copy_len = copy_len;
    memcpy(h->args, args, 4 * argc);
    if (copy_len)
        memcpy(h + 1, gm_ptr(args[s.ptr_arg]), copy_len);
    g_tail.store(tail + size, std::memory_order_seq_cst);
    if (g_sleeping.load(std::memory_order_seq_cst)) {
        std::lock_guard<std::mutex> lock(g_m);
        g_cv.notify_one();
    }
    return true;
}

bool imports_cs_drain() {
    if (!g_worker || t_worker)
        return false;
    const uint64_t tail = g_tail.load(std::memory_order_acquire);
    const bool waited = g_head.load(std::memory_order_acquire) != tail;
    if (waited) {
        if (!spin_until([&] { return g_head.load(std::memory_order_acquire) == tail; })) {
            g_draining.fetch_add(1, std::memory_order_seq_cst);
            std::unique_lock<std::mutex> lock(g_m);
            g_cv.notify_one();
            g_idle_cv.wait(lock, [&] { return g_head.load(std::memory_order_acquire) == tail; });
            g_draining.fetch_sub(1, std::memory_order_seq_cst);
        }
    }
    if (g_drain_hook)
        g_drain_hook();
    return waited;
}

void imports_cs_wait_idle() {
    if (t_worker)
        return;
    // Nothing was ever queued before the worker starts, so an unstarted stream returns here.
    const uint64_t want = g_tail.load(std::memory_order_acquire);
    if (g_head.load(std::memory_order_acquire) >= want)
        return;
    g_draining.fetch_add(1, std::memory_order_seq_cst);
    {
        std::unique_lock<std::mutex> lock(g_m);
        g_cv.notify_one();
        // Timed: from a thread that is not the producer, the guest may keep queueing, and the
        // worker signals only when the ring is empty.
        while (g_head.load(std::memory_order_acquire) < want)
            g_idle_cv.wait_for(lock, std::chrono::milliseconds(1));
    }
    g_draining.fetch_sub(1, std::memory_order_seq_cst);
}

#ifdef POPM_TESTING
uint64_t imports_cs_tail_for_test() {
    return g_tail.load(std::memory_order_acquire);
}
uint64_t imports_cs_ring_bytes_for_test() {
    return RING_BYTES;
}
#endif
