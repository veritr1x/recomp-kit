// Windows message queues belong to their receiving guest threads.
#include "../imports.h"
#include "../loader.h"
#include "../memory.h"
#include "../win32.h"
#include <cstdio>
#include <initializer_list>
#include <string>
#include <vector>

static int checks, failures, host_ticks;
static uint32_t scratch, ready, proceed;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            ++failures;                                                                            \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x);                                        \
        }                                                                                          \
    } while (0)
static uint32_t call(X86 *c, const char *dll, const char *name,
                     std::initializer_list<uint32_t> args = {}) {
    return guest_call(c, imports_resolve(dll, name), args.begin(), int(args.size()));
}
static void proc(X86 *c) {
    set_eax(c, arg(c, 1) == 0x81 ? 1 : 0);
}
static bool waiter() {
    ++host_ticks;
    return false;
}
static void quit_worker(X86 *c) {
    CHECK(call(c, "user32.dll", "PeekMessageA", {scratch + 0x100, 0, 0, 0, 1}) == 0);
    call(c, "user32.dll", "PostQuitMessage", {77});
    call(c, "kernel32.dll", "SetEvent", {ready});
    CHECK(call(c, "kernel32.dll", "WaitForSingleObject", {proceed, 1000}) == 0);
    CHECK(call(c, "user32.dll", "GetMessageA", {scratch + 0x100, 0, 0, 0}) == 0);
    CHECK(rd32(scratch + 0x104) == 0x12 && rd32(scratch + 0x108) == 77);
    set_eax(c, 0);
}
static void messages_worker(X86 *c) {
    call(c, "kernel32.dll", "SetEvent", {ready});
    CHECK(call(c, "user32.dll", "GetMessageW", {scratch + 0x100, 0, 0, 0}) == 1);
    CHECK(rd32(scratch + 0x104) == 0x8001 && rd32(scratch + 0x108) == 0x1234);
    CHECK(call(c, "user32.dll", "GetMessageW", {scratch + 0x100, 0, 0, 0}) == 0);
    CHECK(rd32(scratch + 0x108) == 99);
    set_eax(c, 0);
}
// The console echo sink: every call it receives, so a test sees both the
// text and how many writes it took.
static std::vector<std::string> g_writes;
static void echo_sink(const char *line, size_t length) {
    g_writes.emplace_back(line, length);
}
static std::string joined() {
    std::string all;
    for (const auto &w : g_writes)
        all += w;
    return all;
}
static uint32_t echo_seen; // EM_REPLACESEL messages the echo test's own window got
static void echo_proc(X86 *c) {
    if (arg(c, 1) == 0xc2)
        ++echo_seen;
    set_eax(c, arg(c, 1) == 0x81 ? 1 : 0); // WM_NCCREATE: go on
}
// EM_REPLACESEL to a handle that is no window (a console's "edit" child the kit
// cannot create) reaches the echo sink as whole lines, one call each.
static void console_echo(X86 *c) {
    const uint32_t s = heap_alloc(0x2000, true), cls = heap_alloc(0x100, true);
    auto send = [&](uint32_t hwnd, uint32_t msg, const char *text) {
        gm_put_str(s, text, 0x1800);
        return call(c, "user32.dll", "SendMessageA", {hwnd, msg, 0, s});
    };
    // Off by default.
    g_writes.clear();
    send(0, 0xc2, "off\r\n");
    win32_console_echo_set(echo_sink);
    CHECK(send(0, 0xc2, "Cannot open the file\r\n\r\nsecond") == 0); // the guest still sees 0
    send(0, 0xc2, " line\r\n");
    send(0, 0xb1, "not text\r\n");                                      // EM_SETSEL: not echoed
    CHECK(call(c, "user32.dll", "SendMessageA", {0, 0xc2, 0, 0}) == 0); // null text: skipped
    // A real window gets the message itself, and nothing is echoed.
    const uint32_t proc = imports_alloc_trampoline("test", "echo wndproc", echo_proc, 4);
    gm_put_str(cls + 0x80, "EchoTest", 32);
    wr32(cls + 4, proc);
    wr32(cls + 16, IMAGE_BASE);
    wr32(cls + 36, cls + 0x80);
    CHECK(call(c, "user32.dll", "RegisterClassA", {cls}) != 0);
    const uint32_t win = call(c, "user32.dll", "CreateWindowExA",
                              {0, cls + 0x80, 0, 0, 0, 0, 8, 8, 0, 0, IMAGE_BASE, 0});
    CHECK(win != 0);
    send(win, 0xc2, "to the window\r\n");
    CHECK(echo_seen == 1);
    // SendMessageW: not echoed.
    gm_put_wstr(s, "wide\r\n", 16);
    call(c, "user32.dll", "SendMessageW", {0, 0xc2, 0, s});
    CHECK(g_writes.size() == 2);
    CHECK(joined() == "[guest console] Cannot open the file\n[guest console] second line\n");
    // A line split across two sends comes out whole, in one write; control
    // bytes other than tab become '?'.
    g_writes.clear();
    send(0, 0xc2, "key 0123456789abcdef");
    send(0, 0xc2, "0123456789abcdef x\x01\ty\n");
    CHECK(g_writes.size() == 1);
    CHECK(joined() == "[guest console] key 0123456789abcdef0123456789abcdef x?\ty\n");
    // A long line is one write.
    g_writes.clear();
    std::string longline(1500, 'a');
    send(0, 0xc2, (longline + "\n").c_str());
    CHECK(g_writes.size() == 1 && g_writes[0] == "[guest console] " + longline + "\n");
    // A partial line is forced out at 4 KB; the rest is held, and flushed on demand.
    g_writes.clear();
    std::string big(5000, 'b');
    send(0, 0xc2, big.c_str());
    CHECK(g_writes.size() == 1 && g_writes[0].size() == 16 + 4096 + 1);
    win32_console_echo_flush();
    CHECK(g_writes.size() == 2 &&
          g_writes[1] == "[guest console] " + std::string(5000 - 4096, 'b') + "\n");
    win32_console_echo_flush(); // nothing held: nothing written
    CHECK(g_writes.size() == 2);
    // Off again: a held line is dropped, nothing more is written.
    send(0, 0xc2, "held");
    win32_console_echo_set(nullptr);
    send(0, 0xc2, "after\n");
    win32_console_echo_flush();
    CHECK(g_writes.size() == 2);
    call(c, "user32.dll", "DestroyWindow", {win});
    heap_free(cls);
    heap_free(s);
}
int main() {
    mem_init();
    imports_init();
    win32_init(".");
    X86 *c = loader_context();
    loader_init_context(c);
    sched_set_guest_thread(true);
    scratch = heap_alloc(0x1000, true);
    const uint32_t wndproc = imports_alloc_trampoline("test", "wndproc", proc, 4);
    gm_put_str(scratch + 0x800, "MessageTest", 32);
    wr32(scratch + 4, wndproc);
    wr32(scratch + 16, IMAGE_BASE);
    wr32(scratch + 36, scratch + 0x800);
    CHECK(call(c, "user32.dll", "RegisterClassA", {scratch}) != 0);
    uint32_t window = call(c, "user32.dll", "CreateWindowExA",
                           {0, scratch + 0x800, 0, 0, 0, 0, 8, 8, 0, 0, IMAGE_BASE, 0});
    CHECK(window != 0);
    // VCL creates an invisible application window before its actual forms.
    // Closing that helper bypasses form shutdown while workers still use it.
    CHECK(host_close_target() == window);
    auto make = [&](uint32_t ex, uint32_t style, uint32_t owner) {
        return call(c, "user32.dll", "CreateWindowExA",
                    {ex, scratch + 0x800, 0, style, 0, 0, 8, 8, owner, 0, IMAGE_BASE, 0});
    };
    uint32_t form = make(0, 0x10000000u, window);
    uint32_t modal = make(0, 0x10000000u, form);
    uint32_t child = make(0, 0x50000000u, form);
    uint32_t tool = make(0x80, 0x10000000u, 0);
    uint32_t overlay = make(0x08000000u, 0x10000000u, 0);
    CHECK(form && modal && child && tool && overlay);
    CHECK(host_main_window() == window);
    CHECK(host_close_target() == form); // modal -> visible owner; child/tool ignored
    call(c, "user32.dll", "ShowWindow", {form, 0});
    CHECK(host_close_target() == modal); // do not follow a hidden owner
    call(c, "user32.dll", "ShowWindow", {modal, 0});
    CHECK(host_close_target() == window); // no visible form: retain existing fallback
    call(c, "user32.dll", "DestroyWindow", {tool});
    call(c, "user32.dll", "DestroyWindow", {overlay});
    call(c, "user32.dll", "DestroyWindow", {form}); // also removes child and modal
    CHECK(host_close_target() == window);
    // No helper may consume a key posted to the main thread's window.
    call(c, "user32.dll", "PostMessageA", {window, 0x100, 13, 0});
    ready = call(c, "kernel32.dll", "CreateEventA", {0, 0, 0, 0});
    proceed = call(c, "kernel32.dll", "CreateEventA", {0, 0, 0, 0});
    uint32_t entry = imports_alloc_trampoline("test", "quit_worker", quit_worker, 1);
    uint32_t thread = call(c, "kernel32.dll", "CreateThread", {0, 0, entry, 0, 0, 0});
    CHECK(call(c, "kernel32.dll", "WaitForSingleObject", {ready, 1000}) == 0);
    CHECK(call(c, "user32.dll", "PeekMessageA", {scratch + 0x200, window, 0x100, 0x100, 1}) == 1);
    CHECK(rd32(scratch + 0x208) == 13);
    CHECK(call(c, "user32.dll", "PeekMessageA", {scratch + 0x200, 0xffffffffu, 0, 0, 1}) == 0);
    call(c, "kernel32.dll", "SetEvent", {proceed});
    CHECK(call(c, "kernel32.dll", "WaitForSingleObject", {thread, 1000}) == 0);
    // A helper with an empty GetMessage queue yields without running the host.
    host_set_message_waiter(waiter);
    entry = imports_alloc_trampoline("test", "messages_worker", messages_worker, 1);
    thread = call(c, "kernel32.dll", "CreateThread", {0, 0, entry, 0, 0, scratch + 0x700});
    uint32_t id = rd32(scratch + 0x700);
    CHECK(call(c, "kernel32.dll", "WaitForSingleObject", {ready, 1000}) == 0);
    call(c, "kernel32.dll", "Sleep", {20});
    CHECK(call(c, "user32.dll", "PostThreadMessageA", {id, 0x8001, 0x1234, 0}) == 1);
    CHECK(call(c, "user32.dll", "PostThreadMessageW", {id, 0x12, 99, 0}) == 1);
    CHECK(call(c, "kernel32.dll", "WaitForSingleObject", {thread, 1000}) == 0);
    CHECK(host_ticks == 0);
    CHECK(call(c, "user32.dll", "PostThreadMessageA", {id, 0x8001, 0, 0}) == 0);
    CHECK(call(c, "kernel32.dll", "GetLastError") == 1444);
    // DefWindowProc's close posts quit to its calling thread.
    call(c, "user32.dll", "DefWindowProcA", {window, 0x10, 0, 0});
    CHECK(call(c, "user32.dll", "PeekMessageA", {scratch + 0x200, 0, 0x12, 0x12, 1}) == 1);
    CHECK(rd32(scratch + 0x204) == 0x12);
    host_set_message_waiter(nullptr);
    sched_set_guest_thread(false);
    console_echo(c);
    std::printf("messages: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
