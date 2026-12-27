// Cooperative preemption and timer deadlines without an original image.
#include "../imports.h"
#include "../loader.h"
#include "../memory.h"
#include "../win32.h"
#include "../../platform/os.h"
#include <cstdio>
#include <initializer_list>
#include <atomic>
#include <functional>

static int checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            ++failures;                                                                            \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x);                                        \
        }                                                                                          \
    } while (0)
static uint32_t word, event;
static uint32_t foreign_checkpoints;
static std::atomic<int> active{0}, overlap{0};
static uint32_t passes;
static void handoffs(X86 *c) {
    for (int i = 0; i < 32; ++i) {
        if (active.fetch_add(1) != 0 || !sched_holds_baton())
            overlap.store(1);
        ++passes;
        active.fetch_sub(1);
        host_guest_yield();
    }
    set_eax(c, 0);
}
static void writer(X86 *c) {
    wr32(word, 1);
    set_eax(c, 0);
}
static void checkpoint() {
    if (!sched_is_guest_thread())
        ++foreign_checkpoints;
}
static void *host_poll(void *) {
    os_sleep_us(5000);
    guest_event_signal_from_host(event);
    recomp_backedge_poll();
    sched_checkpoint();
    return nullptr;
}
static uint32_t invoke(X86 *c, const char *name, std::initializer_list<uint32_t> args = {}) {
    return guest_call(c, imports_resolve("kernel32.dll", name), args.begin(), int(args.size()));
}
static double now_s() {
    return double(os_monotonic_ns()) * 1e-9;
}

// ---------------------------------------------------------------------------
// Win32 wait semantics. On Windows, SetEvent, ReleaseSemaphore and ReleaseMutex satisfy the
// threads already waiting on the object inside the call: a ResetEvent, or a zero-timeout wait
// by the releaser itself, right after the call cannot take the object back from them.

struct EvWaiter {
    uint32_t handles = 0; // guest array
    uint32_t n = 0, all = 0;
    uint32_t timeout = 0xffffffffu;
    bool ex = false; // WaitForMultipleObjectsEx (alertable FALSE)
    uint32_t result = 0xdeadu;
    double began = 0, ended = 0;
    bool returned = false;
};
static EvWaiter evw[3];
static void ev_waiter_body(X86 *c, EvWaiter &w) {
    w.began = now_s();
    w.result = w.ex ? invoke(c, "WaitForMultipleObjectsEx", {w.n, w.handles, w.all, w.timeout, 0})
                    : invoke(c, "WaitForMultipleObjects", {w.n, w.handles, w.all, w.timeout});
    w.ended = now_s();
    w.returned = true;
}
static void ev_waiter0(X86 *c) {
    ev_waiter_body(c, evw[0]);
    set_eax(c, 0);
}
static void ev_waiter1(X86 *c) {
    ev_waiter_body(c, evw[1]);
    set_eax(c, 0);
}
static void ev_waiter2(X86 *c) {
    ev_waiter_body(c, evw[2]);
    set_eax(c, 0);
}
// Until the guest thread `t` is parked in its wait (polled, not a fixed time).
static bool wait_until_parked(uint32_t t) {
    for (double t0 = now_s(); now_s() - t0 < 1.0;) {
        if (sched_thread_waiting_for_test(t))
            return true;
        sched_checkpoint();
    }
    return false;
}
// Starts waiter `k` on `hs` and returns once it is parked in its wait.
static uint32_t start_waiter(X86 *c, int k, std::initializer_list<uint32_t> hs, bool all,
                             uint32_t timeout = 0xffffffffu, bool ex = false) {
    EvWaiter &w = evw[k];
    w = EvWaiter{};
    w.timeout = timeout;
    w.ex = ex;
    w.handles = heap_alloc(16, true);
    uint32_t i = 0;
    for (uint32_t h : hs)
        wr32(w.handles + 4 * i++, h);
    w.n = i;
    w.all = all ? 1 : 0;
    static uint32_t entries[3] = {0, 0, 0};
    static const char *const names[3] = {"ev_waiter0", "ev_waiter1", "ev_waiter2"};
    static void (*const bodies[3])(X86 *) = {ev_waiter0, ev_waiter1, ev_waiter2};
    if (!entries[k])
        entries[k] = imports_alloc_trampoline("test", names[k], bodies[k], 1);
    const uint32_t t = invoke(c, "CreateThread", {0, 0, entries[k], 0, 0, 0});
    CHECK(wait_until_parked(t));
    return t;
}
// As a host callback would signal: from a thread that runs no guest code.
static void signal_from_host_thread(uint32_t ev) {
    OsThread *host = os_thread_create(
        [](void *e) -> void * {
            guest_event_signal_from_host(uint32_t(uintptr_t(e)));
            return nullptr;
        },
        (void *)uintptr_t(ev), 0);
    if (host)
        os_thread_join(host);
}
// Where the clock is costly (os_monotonic_is_costly), an import checkpoint reads it only now
// and then, so a slice may outlast the burns below; the checks that a checkpoint yielded at
// a slice's end hold only where every checkpoint reads it.
static bool slice_ends_at_checkpoint() {
    return !os_monotonic_is_costly();
}
static void test_wait_release(X86 *c) {
    // Manual reset: SetEvent then ResetEvent before the waiter is scheduled still releases it.
    {
        const uint32_t m = invoke(c, "CreateEventA", {0, 1, 0, 0});
        const uint32_t t = start_waiter(c, 0, {m}, false);
        CHECK(!evw[0].returned);
        invoke(c, "SetEvent", {m});
        invoke(c, "ResetEvent", {m});
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == 0);
        CHECK(invoke(c, "WaitForSingleObject", {m, 0}) == 0x102); // and it stays reset
        invoke(c, "CloseHandle", {t});
        invoke(c, "CloseHandle", {m});
    }
    // Auto reset with a waiter: the signal goes to the waiter; the setter's own zero-timeout
    // wait right after finds the event unsignalled.
    {
        const uint32_t a = invoke(c, "CreateEventA", {0, 0, 0, 0});
        const uint32_t t = start_waiter(c, 0, {a}, false);
        invoke(c, "SetEvent", {a});
        CHECK(invoke(c, "WaitForSingleObject", {a, 0}) == 0x102);
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == 0);
        invoke(c, "CloseHandle", {t});
        // With nobody waiting it stays signalled until one wait takes it.
        invoke(c, "SetEvent", {a});
        invoke(c, "SetEvent", {a}); // setting a signalled event does not count twice
        CHECK(invoke(c, "WaitForSingleObject", {a, 0}) == 0);
        CHECK(invoke(c, "WaitForSingleObject", {a, 0}) == 0x102);
        invoke(c, "CloseHandle", {a});
    }
    // Auto reset with two waiters: one SetEvent releases exactly one of them.
    {
        const uint32_t a = invoke(c, "CreateEventA", {0, 0, 0, 0});
        const uint32_t t0 = start_waiter(c, 0, {a}, false);
        const uint32_t t1 = start_waiter(c, 1, {a}, false);
        invoke(c, "SetEvent", {a});
        for (double s = now_s(); !evw[0].returned && !evw[1].returned && now_s() - s < 1.0;)
            sched_checkpoint();
        CHECK(int(evw[0].returned) + int(evw[1].returned) == 1);
        CHECK(sched_thread_waiting_for_test(evw[0].returned ? t1 : t0)); // the other still waits
        CHECK(invoke(c, "WaitForSingleObject", {a, 0}) == 0x102);
        invoke(c, "SetEvent", {a});
        CHECK(invoke(c, "WaitForSingleObject", {t0, 1000}) == 0);
        CHECK(invoke(c, "WaitForSingleObject", {t1, 1000}) == 0);
        CHECK(evw[0].result == 0 && evw[1].result == 0);
        for (uint32_t h : {t0, t1, a})
            invoke(c, "CloseHandle", {h});
    }
    // Wait-any on two events: released by the second, with its index.
    {
        const uint32_t a = invoke(c, "CreateEventA", {0, 0, 0, 0});
        const uint32_t m = invoke(c, "CreateEventA", {0, 1, 0, 0});
        const uint32_t t = start_waiter(c, 0, {a, m}, false);
        invoke(c, "SetEvent", {m});
        invoke(c, "ResetEvent", {m});
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].result == 1);
        for (uint32_t h : {t, a, m})
            invoke(c, "CloseHandle", {h});
    }
    // Wait-all: one of two set does not release it and takes nothing; both set release it and
    // the auto-reset one is taken.
    {
        const uint32_t a = invoke(c, "CreateEventA", {0, 0, 0, 0});
        const uint32_t m = invoke(c, "CreateEventA", {0, 1, 0, 0});
        const uint32_t t = start_waiter(c, 0, {a, m}, true);
        invoke(c, "SetEvent", {a});
        CHECK(sched_thread_waiting_for_test(t) && !evw[0].returned);
        CHECK(invoke(c, "WaitForSingleObject", {a, 0}) == 0); // still there for anyone else
        invoke(c, "SetEvent", {a});
        invoke(c, "SetEvent", {m});
        CHECK(invoke(c, "WaitForSingleObject", {a, 0}) == 0x102); // taken by the wait-all
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == 0);
        CHECK(invoke(c, "WaitForSingleObject", {m, 0}) == 0); // manual: stays set
        for (uint32_t h : {t, a, m})
            invoke(c, "CloseHandle", {h});
    }
    // The runtime's own signal (win32_signal_event: timer callbacks) behaves as SetEvent.
    {
        const uint32_t a = invoke(c, "CreateEventA", {0, 0, 0, 0});
        const uint32_t t = start_waiter(c, 0, {a}, false);
        CHECK(win32_signal_event(a, false));
        CHECK(invoke(c, "WaitForSingleObject", {a, 0}) == 0x102);
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == 0);
        invoke(c, "CloseHandle", {t});
        invoke(c, "CloseHandle", {a});
    }
    // A host-thread signal (guest_event_signal_from_host) reaches a parked waiter even when the
    // guest resets the event before any scheduling pass: the checkpoint that applies queued
    // host signals releases the waiters too. Sleep(1) first so the main thread's slice is
    // fresh and the checkpoint does not end it (which would run a pass).
    {
        const uint32_t m = invoke(c, "CreateEventA", {0, 1, 0, 0});
        const uint32_t t = start_waiter(c, 0, {m}, false);
        invoke(c, "Sleep", {1});
        signal_from_host_thread(m);
        invoke(c, "ResetEvent", {m});
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == 0);
        const uint32_t a = invoke(c, "CreateEventA", {0, 0, 0, 0});
        const uint32_t t2 = start_waiter(c, 0, {a}, false);
        invoke(c, "Sleep", {1});
        signal_from_host_thread(a);
        CHECK(invoke(c, "WaitForSingleObject", {a, 0}) == 0x102); // it went to the waiter
        CHECK(invoke(c, "WaitForSingleObject", {t2, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == 0);
        for (uint32_t h : {t, m, t2, a})
            invoke(c, "CloseHandle", {h});
    }
    // ReleaseSemaphore and ReleaseMutex hand the object to a parked waiter at once: the
    // releaser's own zero-timeout wait right after does not get it back.
    {
        const uint32_t sem = invoke(c, "CreateSemaphoreA", {0, 0, 5, 0});
        const uint32_t t = start_waiter(c, 0, {sem}, false);
        CHECK(invoke(c, "ReleaseSemaphore", {sem, 1, 0}) == 1);
        CHECK(invoke(c, "WaitForSingleObject", {sem, 0}) == 0x102);
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == 0);
        // Two counts, one waiter: one count stays.
        const uint32_t t2 = start_waiter(c, 0, {sem}, false);
        CHECK(invoke(c, "ReleaseSemaphore", {sem, 2, 0}) == 1);
        CHECK(invoke(c, "WaitForSingleObject", {sem, 0}) == 0);
        CHECK(invoke(c, "WaitForSingleObject", {sem, 0}) == 0x102);
        CHECK(invoke(c, "WaitForSingleObject", {t2, 1000}) == 0);
        const uint32_t mtx = invoke(c, "CreateMutexA", {0, 1, 0}); // owned by this thread
        const uint32_t t3 = start_waiter(c, 0, {mtx}, false);
        CHECK(invoke(c, "ReleaseMutex", {mtx}) == 1);
        CHECK(invoke(c, "WaitForSingleObject", {mtx, 0}) == 0x102); // the waiter owns it now
        // The waiter ends owning it (the runtime logs the mutex as abandoned).
        CHECK(invoke(c, "WaitForSingleObject", {t3, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == 0);
        for (uint32_t h : {t, t2, t3, sem, mtx})
            invoke(c, "CloseHandle", {h});
    }
    // Mixed wait-any: with several ready the lowest index wins and only it is taken; a parked
    // waiter on {event, semaphore} released by the semaphore reports index 1.
    {
        const uint32_t sem = invoke(c, "CreateSemaphoreA", {0, 1, 5, 0});
        const uint32_t a = invoke(c, "CreateEventA", {0, 0, 1, 0});
        const uint32_t arr = heap_alloc(8, true);
        wr32(arr, sem);
        wr32(arr + 4, a);
        CHECK(invoke(c, "WaitForMultipleObjects", {2, arr, 0, 0}) == 0);
        CHECK(invoke(c, "WaitForSingleObject", {a, 0}) == 0); // the event was not taken
        const uint32_t t = start_waiter(c, 0, {a, sem}, false);
        CHECK(invoke(c, "ReleaseSemaphore", {sem, 1, 0}) == 1);
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].result == 1);
        for (uint32_t h : {t, sem, a})
            invoke(c, "CloseHandle", {h});
    }
    // A timed waiter nobody signals is released at its deadline with WAIT_TIMEOUT.
    {
        const uint32_t m = invoke(c, "CreateEventA", {0, 1, 0, 0});
        const uint32_t t = start_waiter(c, 0, {m}, false, 30);
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        const double took = evw[0].ended - evw[0].began;
        CHECK(evw[0].result == 0x102 && took >= 0.025 && took < 0.300);
        invoke(c, "CloseHandle", {t});
        invoke(c, "CloseHandle", {m});
    }
    // A suspended thread is not a waiter while suspended, as on Windows: the auto-reset
    // signal goes to the other waiter, or stays signalled with nobody else; once resumed the
    // thread waits again and the next SetEvent releases it.
    {
        const uint32_t a = invoke(c, "CreateEventA", {0, 0, 0, 0});
        const uint32_t t = start_waiter(c, 0, {a}, false);
        const uint32_t t1 = start_waiter(c, 1, {a}, false);
        CHECK(invoke(c, "SuspendThread", {t}) == 0);
        invoke(c, "SetEvent", {a});
        CHECK(invoke(c, "WaitForSingleObject", {t1, 1000}) == 0); // the other waiter got it
        CHECK(evw[1].returned && evw[1].result == 0);
        invoke(c, "SetEvent", {a});
        CHECK(invoke(c, "WaitForSingleObject", {t, 20}) == 0x102); // still suspended
        CHECK(!evw[0].returned);
        CHECK(invoke(c, "WaitForSingleObject", {a, 0}) == 0); // nobody took it
        CHECK(invoke(c, "ResumeThread", {t}) == 1);
        CHECK(wait_until_parked(t)); // waiting again
        invoke(c, "SetEvent", {a});
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == 0);
        CHECK(invoke(c, "WaitForSingleObject", {a, 0}) == 0x102);
        for (uint32_t h : {t, t1, a})
            invoke(c, "CloseHandle", {h});
    }
    // A suspended timed waiter is not timed out while suspended either: its wait is decided
    // once it is resumed, objects first, so an event set meanwhile satisfies it although its
    // deadline is past; with nothing set it times out then. The idle scheduler does not spin
    // on the past deadline meanwhile.
    for (bool set : {true, false}) {
        const uint32_t m = invoke(c, "CreateEventA", {0, 1, 0, 0});
        const uint32_t t = start_waiter(c, 0, {m}, false, 10);
        CHECK(invoke(c, "SuspendThread", {t}) == 0);
        invoke(c, "Sleep", {30});
        if (set)
            invoke(c, "SetEvent", {m});
        CHECK(!evw[0].returned);
        CHECK(invoke(c, "ResumeThread", {t}) == 1);
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == (set ? 0u : 0x102u));
        invoke(c, "CloseHandle", {t});
        invoke(c, "CloseHandle", {m});
    }
    // A semaphore count goes to exactly as many waiters as it has counts.
    {
        const uint32_t sem = invoke(c, "CreateSemaphoreA", {0, 0, 5, 0});
        const uint32_t t0 = start_waiter(c, 0, {sem}, false);
        const uint32_t t1 = start_waiter(c, 1, {sem}, false);
        CHECK(invoke(c, "ReleaseSemaphore", {sem, 1, 0}) == 1);
        for (double s0 = now_s(); !evw[0].returned && !evw[1].returned && now_s() - s0 < 1.0;)
            sched_checkpoint();
        CHECK(int(evw[0].returned) + int(evw[1].returned) == 1);
        CHECK(sched_thread_waiting_for_test(evw[0].returned ? t1 : t0));
        CHECK(invoke(c, "WaitForSingleObject", {sem, 0}) == 0x102);
        CHECK(invoke(c, "ReleaseSemaphore", {sem, 1, 0}) == 1);
        CHECK(invoke(c, "WaitForSingleObject", {t0, 1000}) == 0);
        CHECK(invoke(c, "WaitForSingleObject", {t1, 1000}) == 0);
        // Two counts, three waiters: two are released, the third still waits.
        const uint32_t w[3] = {start_waiter(c, 0, {sem}, false), start_waiter(c, 1, {sem}, false),
                               start_waiter(c, 2, {sem}, false)};
        CHECK(invoke(c, "ReleaseSemaphore", {sem, 2, 0}) == 1);
        CHECK(invoke(c, "WaitForSingleObject", {sem, 0}) == 0x102);
        for (double s0 = now_s();
             int(evw[0].returned) + int(evw[1].returned) + int(evw[2].returned) < 2 &&
             now_s() - s0 < 1.0;)
            sched_checkpoint();
        CHECK(int(evw[0].returned) + int(evw[1].returned) + int(evw[2].returned) == 2);
        int still = 0;
        for (uint32_t h : w)
            still += sched_thread_waiting_for_test(h) ? 1 : 0;
        CHECK(still == 1);
        CHECK(invoke(c, "ReleaseSemaphore", {sem, 1, 0}) == 1);
        for (uint32_t h : w)
            CHECK(invoke(c, "WaitForSingleObject", {h, 1000}) == 0);
        CHECK(evw[0].result == 0 && evw[1].result == 0 && evw[2].result == 0);
        for (uint32_t h : {t0, t1, w[0], w[1], w[2], sem})
            invoke(c, "CloseHandle", {h});
    }
    // A recursively owned mutex is handed over only by the release that frees it.
    {
        const uint32_t mtx = invoke(c, "CreateMutexA", {0, 1, 0}); // owned once
        CHECK(invoke(c, "WaitForSingleObject", {mtx, 0}) == 0);    // twice
        const uint32_t t = start_waiter(c, 0, {mtx}, false);
        CHECK(invoke(c, "ReleaseMutex", {mtx}) == 1);
        CHECK(sched_thread_waiting_for_test(t) && !evw[0].returned);
        CHECK(invoke(c, "WaitForSingleObject", {mtx, 0}) == 0); // still this thread's
        CHECK(invoke(c, "ReleaseMutex", {mtx}) == 1);
        CHECK(sched_thread_waiting_for_test(t) && !evw[0].returned);
        CHECK(invoke(c, "ReleaseMutex", {mtx}) == 1); // free now: the waiter owns it
        CHECK(invoke(c, "WaitForSingleObject", {mtx, 0}) == 0x102);
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == 0);
        invoke(c, "CloseHandle", {t});
        invoke(c, "CloseHandle", {mtx});
    }
    // A wait-all over a free mutex and an unset event owns nothing until both are ready.
    {
        const uint32_t mtx = invoke(c, "CreateMutexA", {0, 0, 0});
        const uint32_t m = invoke(c, "CreateEventA", {0, 1, 0, 0});
        const uint32_t t = start_waiter(c, 0, {mtx, m}, true);
        CHECK(invoke(c, "WaitForSingleObject", {mtx, 0}) == 0); // free for this thread
        CHECK(invoke(c, "ReleaseMutex", {mtx}) == 1);
        CHECK(sched_thread_waiting_for_test(t) && !evw[0].returned);
        invoke(c, "SetEvent", {m});
        CHECK(invoke(c, "WaitForSingleObject", {mtx, 0}) == 0x102); // the wait-all owns it
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == 0);
        invoke(c, "CloseHandle", {t});
        invoke(c, "CloseHandle", {mtx});
        invoke(c, "CloseHandle", {m});
    }
    // A signal and a deadline that has just passed: the waiter either is granted (and took
    // the auto-reset event) or timed out (and the event is still set), never a mix. Inside an
    // atomic stretch no pass runs before the SetEvent, so it is granted although its deadline
    // is past; without one, the checkpoint in front of the SetEvent times it out first.
    for (bool atomic : {true, false}) {
        const uint32_t a = invoke(c, "CreateEventA", {0, 0, 0, 0});
        const uint32_t t = start_waiter(c, 0, {a}, false, 20);
        if (atomic)
            sched_atomic_enter(c->r[R_ESP]);
        for (double t0 = now_s(); now_s() - t0 < 0.040;) {
        } // past its deadline, no checkpoint
        invoke(c, "SetEvent", {a});
        if (atomic)
            sched_atomic_leave();
        const uint32_t left = invoke(c, "WaitForSingleObject", {a, 0});
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].returned);
        CHECK((evw[0].result == 0 && left == 0x102) || (evw[0].result == 0x102 && left == 0));
        if (atomic)
            CHECK(evw[0].result == 0);
        else if (slice_ends_at_checkpoint())
            CHECK(evw[0].result == 0x102);
        invoke(c, "CloseHandle", {t});
        invoke(c, "CloseHandle", {a});
    }
    // A mutex whose owner ends while another thread waits on it goes to that waiter with
    // WAIT_ABANDONED.
    {
        const uint32_t mtx = invoke(c, "CreateMutexA", {0, 1, 0}); // owned by this thread
        const uint32_t ta = start_waiter(c, 0, {mtx}, false);      // takes it, then ends
        const uint32_t tb = start_waiter(c, 1, {mtx}, false);
        CHECK(invoke(c, "ReleaseMutex", {mtx}) == 1);
        CHECK(invoke(c, "WaitForSingleObject", {ta, 1000}) == 0);
        CHECK(invoke(c, "WaitForSingleObject", {tb, 1000}) == 0);
        // Whichever got it first ended owning it; the other got it abandoned.
        CHECK(evw[0].result + evw[1].result == 0x80); // WAIT_OBJECT_0 and WAIT_ABANDONED_0
        CHECK(evw[0].result == 0 || evw[1].result == 0);
        for (uint32_t h : {ta, tb, mtx})
            invoke(c, "CloseHandle", {h});
    }
    // WaitForMultipleObjectsEx: Set then Reset still releases its parked waiter.
    {
        const uint32_t m = invoke(c, "CreateEventA", {0, 1, 0, 0});
        const uint32_t t = start_waiter(c, 0, {m}, false, 0xffffffffu, true);
        invoke(c, "SetEvent", {m});
        invoke(c, "ResetEvent", {m});
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == 0);
        invoke(c, "CloseHandle", {t});
        invoke(c, "CloseHandle", {m});
    }
    // PulseEvent is unchanged: it releases the waiter and leaves the event reset.
    {
        const uint32_t m = invoke(c, "CreateEventA", {0, 1, 0, 0});
        const uint32_t t = start_waiter(c, 0, {m}, false);
        invoke(c, "PulseEvent", {m});
        CHECK(invoke(c, "WaitForSingleObject", {m, 0}) == 0x102);
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
        CHECK(evw[0].returned && evw[0].result == 0);
        invoke(c, "CloseHandle", {t});
        invoke(c, "CloseHandle", {m});
    }
}

// ---------------------------------------------------------------------------
// The wait entry checkpoint. With sched_blocking_wait_entry on, a wait that is about to block
// skips the scheduling checkpoint in front of it, and one that returns at once keeps it, so a
// polling loop still yields. A busy worker that checkpoints shows whether the caller yielded.
static std::atomic<bool> compute_stop{false};
static bool compute_ran = false; // set by the worker, cleared by the main thread (one baton)
static void compute(X86 *c) {
    while (!compute_stop.load()) {
        compute_ran = true;
        sched_checkpoint();
    }
    set_eax(c, 0);
}
static void test_wait_entry_checkpoint(X86 *c, bool rule) {
    sched_set_blocking_wait_entry(rule);
    const uint32_t ready = invoke(c, "CreateEventA", {0, 1, 1, 0});
    const uint32_t never = invoke(c, "CreateEventA", {0, 1, 0, 0});
    static uint32_t entry = 0;
    if (!entry)
        entry = imports_alloc_trampoline("test", "compute", compute, 1);
    compute_stop = false;
    const uint32_t busy = invoke(c, "CreateThread", {0, 0, entry, 0, 0, 0});
    CHECK(busy);
    for (double t0 = now_s(); now_s() - t0 < 0.010;)
        sched_checkpoint(); // the worker starts
    const uint32_t one = heap_alloc(4, true), hostev = invoke(c, "CreateEventA", {0, 0, 0, 0});
    struct Case {
        const char *what;
        std::function<uint32_t()> call;
        uint32_t want;
    };
    auto arr1 = [&](uint32_t h) {
        wr32(one, h);
        return one;
    };
    const Case cases[] = {
        {"WFSO ready 0", [&] { return invoke(c, "WaitForSingleObject", {ready, 0}); }, 0},
        {"WFSO never 0", [&] { return invoke(c, "WaitForSingleObject", {never, 0}); }, 0x102},
        {"WFSO ready INFINITE",
         [&] { return invoke(c, "WaitForSingleObject", {ready, 0xffffffffu}); }, 0},
        {"WFMO ready 0",
         [&] { return invoke(c, "WaitForMultipleObjects", {1, arr1(ready), 0, 0}); }, 0},
        {"WFMO never 0",
         [&] { return invoke(c, "WaitForMultipleObjects", {1, arr1(never), 0, 0}); }, 0x102},
        {"WFMO ready INFINITE",
         [&] { return invoke(c, "WaitForMultipleObjects", {1, arr1(ready), 0, 0xffffffffu}); }, 0},
        {"WFMOEx ready 0",
         [&] { return invoke(c, "WaitForMultipleObjectsEx", {1, arr1(ready), 0, 0, 0}); }, 0},
        {"WFMOEx never 0",
         [&] { return invoke(c, "WaitForMultipleObjectsEx", {1, arr1(never), 0, 0, 0}); }, 0x102},
        {"WFSO bad handle INFINITE",
         [&] { return invoke(c, "WaitForSingleObject", {0x7777u, 0xffffffffu}); }, 0xffffffffu},
        {"WFMO count 0 INFINITE",
         [&] { return invoke(c, "WaitForMultipleObjects", {0, one, 0, 0xffffffffu}); },
         0xffffffffu},
        {"WFMO count 65 INFINITE",
         [&] { return invoke(c, "WaitForMultipleObjects", {65, one, 0, 0xffffffffu}); },
         0xffffffffu},
        // A host signal is pending as the wait starts: the wait does not block, so its
        // checkpoint runs.
        {"WFSO host-signalled INFINITE",
         [&] {
             signal_from_host_thread(hostev);
             return invoke(c, "WaitForSingleObject", {hostev, 0xffffffffu});
         },
         0},
    };
    for (const Case &k : cases) {
        compute_ran = false;
        for (double t0 = now_s(); now_s() - t0 < 0.003;) {
        } // past the 1 ms slice, no checkpoint
        const uint32_t got = k.call();
        if (got != k.want || (!compute_ran && slice_ends_at_checkpoint()))
            std::fprintf(stderr, "polling wait (rule %d) %s: got %08x, yielded %d\n", int(rule),
                         k.what, got, int(compute_ran));
        CHECK(got == k.want);
        CHECK(compute_ran || !slice_ends_at_checkpoint());
    }
    // A thread that loops on Wait(host event, INFINITE) with a signal pending every time still
    // ends its slice: a block that comes straight back without handing over does not restart
    // the slice.
    compute_ran = false;
    for (double t0 = now_s(); now_s() - t0 < 0.030;) {
        signal_from_host_thread(hostev);
        invoke(c, "WaitForSingleObject", {hostev, 0xffffffffu});
    }
    if (!compute_ran)
        std::fprintf(stderr, "host-signal wait loop (rule %d) never yielded\n", int(rule));
    CHECK(compute_ran || !slice_ends_at_checkpoint());
    invoke(c, "CloseHandle", {hostev});
    compute_stop = true;
    CHECK(invoke(c, "WaitForSingleObject", {busy, 1000}) == 0);
    for (uint32_t h : {ready, never, busy})
        invoke(c, "CloseHandle", {h});
    sched_set_blocking_wait_entry(false);
}

// The window the rule closes, made deterministic: the worker sets `asleep` (which releases
// the main thread, parked on it) and its slice runs out before its next import, the
// Wait(owns, INFINITE) it parks in. The main thread then sets and resets `owns`, as a front
// end taking the device back does. If the checkpoint at the wait's entry handed the baton
// over, the worker was not yet waiting and never wakes; with the rule it parks first, the
// SetEvent releases it, and the ResetEvent no longer matters.
static uint32_t gap_asleep, gap_owns;
static bool gap_woke = false;
static void gap_worker(X86 *c) {
    invoke(c, "SetEvent", {gap_asleep});
    for (double t0 = now_s(); now_s() - t0 < 0.003;) {
    } // translated code with no import: the slice runs out
    gap_woke = invoke(c, "WaitForSingleObject", {gap_owns, 0xffffffffu}) == 0;
    set_eax(c, 0);
}
static bool test_wait_entry_gap(X86 *c) {
    gap_asleep = invoke(c, "CreateEventA", {0, 0, 0, 0});
    gap_owns = invoke(c, "CreateEventA", {0, 1, 0, 0});
    gap_woke = false;
    static uint32_t entry = 0;
    if (!entry)
        entry = imports_alloc_trampoline("test", "gap_worker", gap_worker, 1);
    const uint32_t t = invoke(c, "CreateThread", {0, 0, entry, 0, 0, 0});
    CHECK(invoke(c, "WaitForSingleObject", {gap_asleep, 1000}) == 0);
    invoke(c, "SetEvent", {gap_owns});
    invoke(c, "ResetEvent", {gap_owns});
    const bool woke = invoke(c, "WaitForSingleObject", {t, 200}) == 0 && gap_woke;
    if (!woke) { // unblock it so the suite can go on
        invoke(c, "SetEvent", {gap_owns});
        CHECK(invoke(c, "WaitForSingleObject", {t, 1000}) == 0);
    }
    for (uint32_t h : {t, gap_asleep, gap_owns})
        invoke(c, "CloseHandle", {h});
    return woke;
}

// A game's own WaitForSingleObject shim, registered over the kit's: the rule does not apply
// to it, so the dispatcher's checkpoint still runs in front of it and a polling loop yields.
static void game_wait_shim(X86 *c) {
    set_eax(c, 0x102);
}
static void test_wait_entry_replaced_shim(X86 *c) {
    static const ImportShim game_wait[] = {
        {"KERNEL32.dll", "WaitForSingleObject", 2, game_wait_shim}};
    imports_register(game_wait, 1);
    sched_set_blocking_wait_entry(true);
    static uint32_t entry = 0;
    if (!entry)
        entry = imports_alloc_trampoline("test", "compute", compute, 1);
    compute_stop = false;
    const uint32_t busy = invoke(c, "CreateThread", {0, 0, entry, 0, 0, 0});
    for (double t0 = now_s(); now_s() - t0 < 0.010;)
        sched_checkpoint(); // the worker starts
    compute_ran = false;
    for (double t0 = now_s(); now_s() - t0 < 0.003;) {
    } // past the 1 ms slice, no checkpoint
    CHECK(invoke(c, "WaitForSingleObject", {busy, 0xffffffffu}) == 0x102);
    CHECK(compute_ran || !slice_ends_at_checkpoint());
    compute_stop = true;
    for (double t0 = now_s(); now_s() - t0 < 0.010;)
        sched_checkpoint(); // the worker ends
    sched_set_blocking_wait_entry(false);
    invoke(c, "CloseHandle", {busy});
}

// ---------------------------------------------------------------------------
// A render-thread hand-off built on four events, replayed as a game drives it:
//   asleep  auto, unsignalled    set by the worker when it parks after a frame
//   done    manual, signalled    the last frame handed over has been executed
//   owns    manual, unsignalled  the worker owns the device
//   wake    auto, unsignalled    there is a frame (or a device request) for the worker
// plus a data word the worker exchanges to 0 to take the frame number. The front end takes
// the device back by ResetEvent(owns) right after it sees `owns` set, so a worker that was
// not yet parked on `owns` when it was set and reset never wakes: both threads block.
struct HandoffReplay {
    uint32_t asleep = 0, done = 0, owns = 0, wake = 0;
    uint32_t data = 0;       // guest word holding the frame to execute
    uint32_t wake_array = 0; // &wake, for WaitForMultipleObjects
    uint32_t executed = 0, last = 0, out_of_order = 0;
    bool quit = false;
    double exec_seconds = 0; // how long executing one frame takes
};
static HandoffReplay hr;
static void hr_execute(uint32_t frame) {
    if (frame != hr.last + 1)
        ++hr.out_of_order;
    hr.last = frame;
    ++hr.executed;
    // Translated code with no import in it: time passes, the slice runs out, nothing yields.
    for (double t0 = now_s(); now_s() - t0 < hr.exec_seconds;) {
    }
}
static void hr_worker(X86 *c) {
    uint32_t frame = 0;
    for (;;) {
        invoke(c, "WaitForMultipleObjects", {1, hr.wake_array, 0, 0xffffffffu});
        if (hr.quit)
            break;
        // The front end holds the device: execute what is there, then give it up and park
        // until the device is handed back.
        if (invoke(c, "WaitForSingleObject", {hr.owns, 0}) == 0x102) {
            frame = invoke(c, "InterlockedExchange", {hr.data, 0});
            if (frame) {
                hr_execute(frame);
                invoke(c, "SetEvent", {hr.done});
            }
            invoke(c, "SetEvent", {hr.asleep});
            invoke(c, "WaitForSingleObject", {hr.owns, 0xffffffffu});
            if (hr.quit)
                break;
        }
        if (!frame) {
            frame = invoke(c, "InterlockedExchange", {hr.data, 0});
            if (!frame)
                continue;
            hr_execute(frame);
            invoke(c, "SetEvent", {hr.done});
        }
        frame = 0;
    }
    set_eax(c, 0);
}
// The front end's side. Its waits carry a 2 s guard instead of INFINITE so a lost wake-up
// fails the test instead of hanging it; the worker's waits are INFINITE.
static const uint32_t HANDOFF_GUARD_MS = 2000;
static void test_handoff_replay(X86 *c, double exec_seconds, uint32_t frames) {
    hr = HandoffReplay{};
    hr.exec_seconds = exec_seconds;
    hr.asleep = invoke(c, "CreateEventA", {0, 0, 0, 0});
    hr.done = invoke(c, "CreateEventA", {0, 1, 1, 0});
    hr.owns = invoke(c, "CreateEventA", {0, 1, 0, 0});
    hr.wake = invoke(c, "CreateEventA", {0, 0, 0, 0});
    CHECK(hr.asleep && hr.done && hr.owns && hr.wake);
    hr.data = heap_alloc(8, true);
    hr.wake_array = hr.data + 4;
    wr32(hr.wake_array, hr.wake);
    static uint32_t entry = 0;
    if (!entry)
        entry = imports_alloc_trampoline("test", "hr_worker", hr_worker, 1);
    const uint32_t id = heap_alloc(4, true);
    const uint32_t thread = invoke(c, "CreateThread", {0, 0, entry, 0, 4, id}); // suspended
    CHECK(thread);
    // The front end owns the device after creating it, gives it to the worker, then resumes it.
    bool owned = true, lost = false;
    auto release = [&] {
        if (owned) {
            invoke(c, "SetEvent", {hr.owns});
            owned = false;
        }
    };
    auto take = [&] {
        if (owned || lost)
            return;
        if (invoke(c, "WaitForSingleObject", {hr.owns, 0}) != 0x102) {
            invoke(c, "ResetEvent", {hr.owns});
            invoke(c, "SetEvent", {hr.wake});
            if (invoke(c, "WaitForSingleObject", {hr.asleep, HANDOFF_GUARD_MS}) != 0)
                lost = true;
        }
        owned = true;
    };
    auto issue = [&](uint32_t frame) {
        if (lost)
            return;
        if (invoke(c, "WaitForSingleObject", {hr.done, HANDOFF_GUARD_MS}) != 0) {
            lost = true;
            return;
        }
        invoke(c, "ResetEvent", {hr.done});
        wr32(hr.data, frame); // a plain store, published by the SetEvent
        invoke(c, "SetEvent", {hr.wake});
    };
    release();
    CHECK(invoke(c, "ResumeThread", {thread}) == 1);
    for (uint32_t frame = 1; frame <= frames && !lost; ++frame) {
        switch (frame % 4) {
        case 0: // a frame with no front-end device use
            issue(frame);
            break;
        case 1: // the front end takes the device after issuing, and gives it back
            issue(frame);
            take();
            release();
            break;
        case 2: // takes it before issuing (issues while it owns the device)
            take();
            issue(frame);
            release();
            break;
        default: // takes it twice around a release, nothing in between
            issue(frame);
            take();
            release();
            take();
            release();
            break;
        }
    }
    take(); // the worker has executed everything and sleeps
    std::printf("scheduler: hand-off replay, %.1f ms a frame: %u of %u frames executed%s\n",
                exec_seconds * 1e3, hr.executed, frames,
                lost ? " (lost wake-up: both threads blocked)" : "");
    CHECK(!lost);
    CHECK(hr.executed == frames && hr.out_of_order == 0);
    // Shut the worker down: it wakes from `owns` (parked) or `wake` and sees quit.
    hr.quit = true;
    invoke(c, "SetEvent", {hr.owns});
    invoke(c, "SetEvent", {hr.wake});
    CHECK(invoke(c, "WaitForSingleObject", {thread, 1000}) == 0);
    for (uint32_t h : {hr.asleep, hr.done, hr.owns, hr.wake, thread})
        invoke(c, "CloseHandle", {h});
}
int main() {
    mem_init();
    imports_init();
    win32_init(".");
    X86 *c = loader_context();
    loader_init_context(c);
    sched_set_guest_thread(true);
    word = heap_alloc(16, true);
    const uint32_t entry = imports_alloc_trampoline("test", "writer", writer, 1);
    auto spawn = [&] {
        wr32(word, 0);
        return invoke(c, "CreateThread", {0, 0, entry, 0, 0, 0});
    };
    uint32_t thread = spawn();
    CHECK(thread);
    c->backedge_count = 0;
    for (int i = 0; i < 4095; ++i)
        RECOMP_BACKEDGE(c);
    CHECK(rd32(word) == 0 && c->backedge_count == 4095);
    RECOMP_BACKEDGE(c);
    CHECK(c->backedge_count == 0);
    // A new worker may checkpoint once before entering its first shim.
    // It must still run within two budget polls, with no import in this loop.
    for (int i = 0; i < 4096; ++i)
        RECOMP_BACKEDGE(c);
    CHECK(rd32(word) == 1);
    CHECK(invoke(c, "WaitForSingleObject", {thread, 100}) == 0);

    thread = spawn();
    CHECK(thread);
    c->backedge_count = 0;
    sched_atomic_enter(c->r[R_ESP]);
    for (int i = 0; i < 8192; ++i)
        RECOMP_BACKEDGE(c);
    CHECK(rd32(word) == 0);
    sched_atomic_leave();
    for (int i = 0; i < 8192; ++i)
        RECOMP_BACKEDGE(c);
    CHECK(rd32(word) == 1);
    CHECK(invoke(c, "WaitForSingleObject", {thread, 100}) == 0);

    event = invoke(c, "CreateEventA", {0, 1, 0, 0});
    thread = spawn();
    CHECK(thread);
    sched_set_checkpoint(checkpoint);
    OsThread *host = os_thread_create(host_poll, nullptr, 0);
    CHECK(host != nullptr);
    if (host)
        os_thread_join(host);
    CHECK(rd32(word) == 0 && foreign_checkpoints == 0);
    c->backedge_count = 0;
    for (int i = 0; i < 8192; ++i)
        RECOMP_BACKEDGE(c);
    CHECK(rd32(word) == 1);
    CHECK(invoke(c, "WaitForSingleObject", {event, 0}) == 0);
    CHECK(invoke(c, "WaitForSingleObject", {thread, 100}) == 0);
    sched_set_checkpoint(nullptr);

    uint32_t timer = invoke(c, "CreateWaitableTimerA", {0, 0, 0});
    CHECK(timer != 0);
    const uint32_t due = word + 8;
    wr64(due, uint64_t(int64_t(-200000))); // 20 ms, in 100 ns units
    CHECK(invoke(c, "SetWaitableTimer", {timer, due, 0, 0, 0, 0}) == 1);
    const uint64_t start = os_monotonic_ns();
    CHECK(invoke(c, "WaitForSingleObject", {timer, 0xffffffffu}) == 0);
    const uint64_t elapsed = os_monotonic_ns() - start;
    CHECK(elapsed >= 10000000 && elapsed < 250000000);
    const uint32_t many = heap_alloc(16 * 4, true);
    const uint32_t handoff_entry = imports_alloc_trampoline("test", "handoffs", handoffs, 1);
    for (uint32_t i = 0; i < 16; ++i) {
        uint32_t handle = invoke(c, "CreateThread", {0, 0, handoff_entry, 0, 0, 0});
        CHECK(handle != 0);
        wr32(many + 4 * i, handle);
    }
    CHECK(invoke(c, "WaitForMultipleObjects", {16, many, 1, 4000}) == 0);
    CHECK(passes == 16 * 32 && overlap.load() == 0 && active.load() == 0);
    for (bool rule : {false, true}) {
        sched_set_blocking_wait_entry(rule);
        test_wait_release(c);
        test_wait_entry_checkpoint(c, rule);
    }
    sched_set_blocking_wait_entry(true);
    for (int i = 0; i < 20; ++i)
        CHECK(test_wait_entry_gap(c));
    sched_set_blocking_wait_entry(false);
    // Without the rule the wake-up is lost (the kit's default, kept so scheduling does not
    // change for games that do not ask for it).
    if (slice_ends_at_checkpoint())
        CHECK(!test_wait_entry_gap(c));
    // The replay only with the rule on: without it, an OS stall of a slice's length between
    // the worker's SetEvent(asleep) and its Wait(owns) reopens the window the rule closes.
    sched_set_blocking_wait_entry(true);
    test_handoff_replay(c, 0.0, 1000);
    test_handoff_replay(c, 0.0015, 200); // frames longer than a slice
    sched_set_blocking_wait_entry(false);
    // Last: it replaces the kit's WaitForSingleObject for the rest of the process.
    test_wait_entry_replaced_shim(c);
    sched_set_guest_thread(false);
    std::printf("scheduler: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
