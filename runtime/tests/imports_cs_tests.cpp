// imports_cs_tests.cpp - the import command stream (imports_cs.h) without an original image.
//
// Deferred calls run in order on the worker from a copy of their pointer data; the ring wraps
// with a wrap marker in its last bytes.
#include "../guest.h"
#include "../imports.h"
#include "../imports_cs.h"
#include "../loader.h"
#include "../memory.h"
#include "../win32.h"
#include "../../platform/os.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

static int checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            ++failures;                                                                            \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x);                                        \
        }                                                                                          \
    } while (0)

// What the deferred shim saw, in the order it ran.
struct Seen {
    uint32_t a = 0;
    uint32_t first = 0; // the first word its pointer argument named
    bool on_worker = false;
};
static std::vector<Seen> g_seen; // written by whichever thread runs the shim, one at a time
static std::atomic<int> g_slow_ms{0};

// (a, pointer to n words, n): records a and the first word.
static void set_shim(X86 *c) {
    if (int ms = g_slow_ms.load())
        os_sleep_us(uint64_t(ms) * 1000);
    Seen s;
    s.a = arg(c, 0);
    s.first = arg(c, 2) ? rd32(arg(c, 1)) : 0;
    s.on_worker = imports_cs_on_worker();
    g_seen.push_back(s);
    set_eax(c, 0);
}
static void get_shim(X86 *c) {
    set_eax(c, (uint32_t)g_seen.size());
}

int main() {
    mem_init();
    imports_init();
    win32_init(".");
    X86 *c = loader_context();
    loader_init_context(c);
    sched_set_guest_thread(true);

    static const ImportDeferSpec specs[] = {{"Dev::Set", 1, 4, 2}};
    imports_cs_register(specs, 1);
    const uint32_t set = imports_alloc_trampoline("d3dtest.dll", "Dev::Set", set_shim, 3);
    const uint32_t get = imports_alloc_trampoline("d3dtest.dll", "Dev::Get", get_shim, 0);
    const uint32_t data = heap_alloc(256, true);

    // Deferred: S_OK at once, run on the worker, in order, from a copy of the pointer data.
    for (uint32_t i = 0; i < 3; ++i) {
        wr32(data, 100 + i);
        const uint32_t args[] = {i, data, 1};
        CHECK(guest_call(c, set, args, 3) == 0);
        wr32(data, 0xdead); // after the call: the deferred shim must not see it
    }
    CHECK(guest_call(c, get, nullptr, 0) == 3); // a dependent import drained the queue first
    CHECK(g_seen.size() == 3);
    for (uint32_t i = 0; i < 3 && i < g_seen.size(); ++i) {
        CHECK(g_seen[i].a == i && g_seen[i].first == 100 + i);
        CHECK(g_seen[i].on_worker);
    }

    // The ring wraps with its wrap marker in the ring's last 8 bytes (the smallest gap an entry
    // can leave, every entry being 8-aligned): every call still runs, once, in order. The sizes
    // are measured, not assumed: entries of 1..22 words, then a fill that leaves 8 bytes.
    {
        g_seen.clear();
        uint32_t next = 0;
        auto call = [&](uint32_t words) {
            wr32(data, 0x5000u + next);
            const uint32_t args[] = {next++, data, words};
            guest_call(c, set, args, 3);
        };
        const uint64_t ring = imports_cs_ring_bytes_for_test();
        uint32_t words_for[256] = {}; // entry bytes / 8 -> words giving that size
        for (uint32_t words = 22; words >= 1; --words) {
            const uint64_t before = imports_cs_tail_for_test();
            call(words);
            const uint64_t size = imports_cs_tail_for_test() - before;
            if (size / 8 < 256)
                words_for[size / 8] = words;
        }
        const uint64_t smallest = 8 * [&] {
            for (uint32_t i = 1; i < 256; ++i)
                if (words_for[i])
                    return i;
            return 0u;
        }();
        CHECK(smallest > 8);
        bool reached = smallest > 8;
        while (reached) {
            const uint64_t at = imports_cs_tail_for_test() % ring;
            if (at == ring - 8)
                break;
            const uint64_t rem = ring - 8 - at;
            if (rem < 256 * 8 && words_for[rem / 8])
                call(words_for[rem / 8]);
            else if (rem >= 2 * smallest)
                call(words_for[smallest / 8]);
            else
                reached = false; // no size closes the gap: the measured sizes are not contiguous
        }
        CHECK(reached);
        const uint64_t before = imports_cs_tail_for_test();
        call(1); // wraps: the marker takes the last 8 bytes
        CHECK(imports_cs_tail_for_test() - before == 8 + smallest);
        for (uint32_t i = 0; i < 1000; ++i)
            call(1 + i % 22);
        CHECK(guest_call(c, get, nullptr, 0) == next);
        bool ordered = g_seen.size() == next;
        for (uint32_t i = 0; ordered && i < next; ++i)
            ordered = g_seen[i].a == i && g_seen[i].first == 0x5000u + i;
        CHECK(ordered);
    }

    std::printf("imports_cs: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
