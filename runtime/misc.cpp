// misc.cpp - the smaller import sets: GDI32, ADVAPI32 (registry), SHELL32,
// ole32, IMM32, WSOCK32 and the non-audio half of WINMM (the millisecond
// clock, multimedia timers and mmio file access). MIDI and aux output are
// logging-only here; real audio belongs to the audio task.
#include "guest.h"
#include "imports.h"
#include "game_config.h"
#include "layout.h"
#include "memory.h"
#include "win32.h"
#include "loader.h"
#include "resources.h"
#include <algorithm>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../platform/os.h"
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <set>
#include <vector>

// kernel32.cpp: a guest path relative to the game's root, lower case and '/'
// separated ([processes] names programs this way).
std::string normalised_relative(const std::string &guest_path);
static std::string lower_ascii(std::string s) {
    for (char &ch : s)
        if (ch >= 'A' && ch <= 'Z')
            ch = char(ch - 'A' + 'a');
    return s;
}

// ---------------------------------------------------------------------------
// Clock
// ---------------------------------------------------------------------------
namespace {
// Atomic: set by the first read, and a guest thread running free reads it as well
// (host_millis_quiet).
std::atomic<uint64_t> g_epoch_us{0};
uint32_t (*g_time_source)() = nullptr;
uint32_t (*g_quiet_time_source)() = nullptr;
// Not owned and not copied: every caller passes a string literal, and this is
// read from a run record writer that may run at exit, by which time anything
// with a lifetime would be a question.
const char *g_clock_desc = nullptr;

uint64_t now_us() {
    return os_wall_time_us();
}
} // namespace

uint32_t host_millis() {
    if (g_time_source)
        return g_time_source();
    uint64_t epoch = g_epoch_us.load(std::memory_order_relaxed);
    if (!epoch) {
        epoch = now_us();
        g_epoch_us.store(epoch, std::memory_order_relaxed);
    }
    return (uint32_t)((now_us() - epoch) / 1000ull);
}
// A microsecond clock for QueryPerformanceCounter, on host_millis()'s time line
// but finer: the wall clock under host_millis() has only milliseconds in a
// browser, where os_monotonic_ns() is performance.now(). The offset from the
// monotonic clock to that line is set by the first read and kept while the
// result stays inside the millisecond host_millis() reports; it is reset only
// when the two disagree (a host time source that steps, a new source, the wall
// clock drifting from the monotonic one), so the count never runs ahead of
// GetTickCount nor falls behind it. Atomic: a guest thread running free reads
// it too (host_micros_quiet). A pinned clock has only milliseconds and stays
// on them, so a pinned run reads the same numbers every time.
namespace {
constexpr int64_t k_no_micro_offset = INT64_MIN;
std::atomic<int64_t> g_micro_offset{k_no_micro_offset};

uint64_t micros_on(uint32_t ms) {
    const uint64_t line = (uint64_t)ms * 1000ull;
    if (host_time_source_is_pinned())
        return line;
    const int64_t mono = (int64_t)(os_monotonic_ns() / 1000ull);
    const int64_t off = g_micro_offset.load(std::memory_order_relaxed);
    if (off != k_no_micro_offset) {
        const int64_t us = mono + off;
        if (us >= (int64_t)line && us < (int64_t)line + 1000)
            return (uint64_t)us;
        // Back inside this millisecond, at whichever edge it left by.
        const int64_t edge = us < (int64_t)line ? (int64_t)line : (int64_t)line + 999;
        g_micro_offset.store(edge - mono, std::memory_order_relaxed);
        return (uint64_t)edge;
    }
    g_micro_offset.store((int64_t)line - mono, std::memory_order_relaxed);
    return line;
}
} // namespace

uint64_t host_micros() {
    return micros_on(host_millis());
}
bool host_micros_quiet(uint64_t *out) {
    uint32_t ms;
    if (!host_millis_quiet(&ms))
        return false;
    *out = micros_on(ms);
    return true;
}

// A new source drops the quiet version of the old one: it may read another clock.
void host_set_time_source(uint32_t (*fn)()) {
    g_time_source = fn;
    g_quiet_time_source = nullptr;
}
void host_set_quiet_time_source(uint32_t (*fn)()) {
    g_quiet_time_source = fn;
}

// ---------------------------------------------------------------------------
// The pinned clock. One counter, here, so that the parity fixture and the boot
// hosts pin the same thing rather than each keeping their own.
//
// Atomic because the guest reads it from every thread it runs, while the host
// advances it from the one that presents. Relaxed is enough: nothing is
// published through it, and a reader a step behind sees a time that was true a
// moment ago, which is the most any clock offers.
// ---------------------------------------------------------------------------
namespace {
std::atomic<bool> g_pin_on{false};
std::atomic<uint32_t> g_pin_ms{0};
uint32_t g_pin_step = 0;
// Static, because host_set_clock_description does not copy: it is read at exit
// by the run record writer, so anything with a shorter life would be a
// question. Sixty-four bytes holds "pinned start=4294967295 step=4294967295".
char g_pin_desc[64];

uint32_t pinned_millis() {
    return g_pin_ms.load(std::memory_order_relaxed);
}
} // namespace

void host_set_time_source_pinned(uint32_t start_ms, uint32_t step_ms) {
    g_pin_ms.store(start_ms, std::memory_order_relaxed);
    g_pin_step = step_ms;
    g_pin_on.store(true, std::memory_order_release);
    snprintf(g_pin_desc, sizeof g_pin_desc, "pinned start=%u step=%u", start_ms, step_ms);
    host_set_clock_description(g_pin_desc);
    host_set_time_source(pinned_millis);
}

void host_pinned_clock_advance() {
    if (!g_pin_on.load(std::memory_order_acquire))
        return;
    g_pin_ms.fetch_add(g_pin_step, std::memory_order_relaxed);
}

void host_clear_time_source() {
    g_pin_on.store(false, std::memory_order_release);
    g_pin_step = 0;
    g_time_source = nullptr;
    g_quiet_time_source = nullptr;
    g_clock_desc = nullptr; // back to "monotonic"
}

bool host_time_source_is_pinned() {
    return g_pin_on.load(std::memory_order_acquire);
}
uint32_t host_pinned_clock_value() {
    return pinned_millis();
}
uint32_t host_pinned_clock_step() {
    return g_pin_on.load(std::memory_order_acquire) ? g_pin_step : 0u;
}
void host_set_clock_description(const char *text) {
    g_clock_desc = text;
}
const char *host_clock_description() {
    return g_clock_desc ? g_clock_desc : "monotonic";
}

// ---------------------------------------------------------------------------
// The cadence trace.
//
// What it is for: the display work needs to know how often the guest is asking
// the time and how often anything ticks, because a frame rate that looks wrong
// is often a loop that is being paced by something other than frames. Recording
// intervals rather than absolute times is deliberate - two runs start at
// different moments and a diff of absolute stamps is all noise - and measuring
// them on the GUEST's clock rather than the wall is deliberate too, so that a
// pinned run's cadence is the pin's steps and two pinned runs can be compared
// at all.
//
// A note on what is NOT here: this game installs no window timer. There is no
// SetTimer shim in the runtime and no WM_TIMER anywhere in it, so the WM_TIMER
// kind records what reaches host_post_message and nothing else, and a real
// run's trace has no WM_TIMER lines in it. That is an absence of timers, not an
// absence of instrumentation, and the difference matters to whoever reads the
// trace: a missing kind here means the game never did it.
// ---------------------------------------------------------------------------
namespace {
std::mutex g_cadence_mutex;
FILE *g_cadence = nullptr;
// Last event time per kind, on the guest's clock. Small and fixed: three kinds.
struct CadenceKind {
    const char *name;
    uint32_t last;
    bool seen;
};
CadenceKind g_cadence_kinds[] = {
    {"timeGetTime", 0, false}, {"GetTickCount", 0, false}, {"QueryPerformanceCounter", 0, false},
    {"WM_TIMER", 0, false},    {"mm_callback", 0, false},
};
} // namespace

void host_set_cadence_trace(const char *path) {
    std::lock_guard<std::mutex> lock(g_cadence_mutex);
    if (g_cadence) {
        fclose(g_cadence);
        g_cadence = nullptr;
    }
    for (CadenceKind &k : g_cadence_kinds)
        k.seen = false;
    if (!path || !*path)
        return;
    g_cadence = fopen(path, "w");
    if (!g_cadence)
        LOGW("cadence trace: cannot write %s; the run continues untraced", path);
}

void host_note_cadence(const char *kind) {
    if (!g_cadence || !kind)
        return; // the common case, unlocked
    // NOT host_millis(). A boot host's time source is boot_time_source, which
    // counts a poll on every read and takes a stall-breaking step after 256 of
    // them - so reading the clock to timestamp a trace would make a traced run
    // pace differently from an untraced one, and the trace would be measuring
    // its own effect on the thing it measures.
    //
    // Pinned, the counter is readable directly with no side effect. Unpinned,
    // boot_clock_poll() returns immediately and there is no poll to miscount,
    // so host_millis() is safe and is the only way to get a real time.
    uint32_t now = host_time_source_is_pinned() ? host_pinned_clock_value() : host_millis();
    std::lock_guard<std::mutex> lock(g_cadence_mutex);
    if (!g_cadence)
        return; // closed while we waited
    for (CadenceKind &k : g_cadence_kinds) {
        if (strcmp(k.name, kind) != 0)
            continue;
        // The first event of a kind sets the baseline and prints nothing:
        // there is no interval before the first one, and printing a zero
        // would put a gap in the histogram that no run ever had.
        if (k.seen)
            fprintf(g_cadence, "%s,%u\n", k.name, now - k.last);
        k.last = now;
        k.seen = true;
        fflush(g_cadence); // a killed run keeps its trace
        return;
    }
}

// The clock for a thread without the baton (win32.h). The cadence trace records every
// clock read, taking its lock and the clock's side effects, so a traced run reads on the
// baton, as it always has.
bool host_millis_quiet(uint32_t *out) {
    if (g_cadence)
        return false;
    if (host_time_source_is_pinned()) {
        *out = host_pinned_clock_value();
        return true;
    }
    if (uint32_t (*quiet)() = g_quiet_time_source) {
        *out = quiet();
        return true;
    }
    const uint64_t epoch = g_epoch_us.load(std::memory_order_relaxed);
    if (g_time_source || !epoch)
        return false; // no quiet version of this host's clock, or none read yet
    *out = (uint32_t)((now_us() - epoch) / 1000ull);
    return true;
}

// ---------------------------------------------------------------------------
// A very small JSON reader/writer for the registry file. Supports objects,
// strings and integers, which is all the registry backing store needs.
// ---------------------------------------------------------------------------
namespace {

struct JValue {
    enum Kind { OBJ, STR, NUM } kind = OBJ;
    std::map<std::string, JValue> obj;
    std::string str;
    long long num = 0;
};

struct JParser {
    const std::string &s;
    size_t i = 0;
    bool ok = true;
    explicit JParser(const std::string &src) : s(src) {}

    void ws() {
        while (i < s.size() && isspace((unsigned char)s[i]))
            ++i;
    }

    std::string parse_string() {
        std::string out;
        if (i >= s.size() || s[i] != '"') {
            ok = false;
            return out;
        }
        ++i;
        while (i < s.size() && s[i] != '"') {
            char ch = s[i++];
            if (ch == '\\' && i < s.size()) {
                char e = s[i++];
                switch (e) {
                case 'n':
                    out.push_back('\n');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 'u': {
                    if (i + 4 <= s.size()) {
                        int v = (int)strtol(s.substr(i, 4).c_str(), nullptr, 16);
                        i += 4;
                        out.push_back((char)(v & 0xff));
                    }
                    break;
                }
                default:
                    out.push_back(e);
                    break;
                }
            } else {
                out.push_back(ch);
            }
        }
        if (i < s.size())
            ++i;
        return out;
    }

    JValue parse() {
        ws();
        JValue v;
        if (i >= s.size()) {
            ok = false;
            return v;
        }
        if (s[i] == '{') {
            ++i;
            v.kind = JValue::OBJ;
            ws();
            if (i < s.size() && s[i] == '}') {
                ++i;
                return v;
            }
            while (ok && i < s.size()) {
                ws();
                std::string key = parse_string();
                ws();
                if (i < s.size() && s[i] == ':')
                    ++i;
                else {
                    ok = false;
                    break;
                }
                v.obj[key] = parse();
                ws();
                if (i < s.size() && s[i] == ',') {
                    ++i;
                    continue;
                }
                if (i < s.size() && s[i] == '}') {
                    ++i;
                    break;
                }
                ok = false;
            }
        } else if (s[i] == '"') {
            v.kind = JValue::STR;
            v.str = parse_string();
        } else {
            v.kind = JValue::NUM;
            size_t start = i;
            while (i < s.size() && (isdigit((unsigned char)s[i]) || s[i] == '-' || s[i] == '+'))
                ++i;
            if (start == i) {
                ok = false;
                return v;
            }
            v.num = strtoll(s.substr(start, i - start).c_str(), nullptr, 10);
        }
        return v;
    }
};

std::string json_escape(const std::string &s) {
    std::string out;
    for (unsigned char ch : s) {
        switch (ch) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (ch < 0x20 || ch >= 0x7f) {
                char buf[8];
                snprintf(buf, sizeof buf, "\\u%04x", ch);
                out += buf;
            } else {
                out.push_back((char)ch);
            }
        }
    }
    return out;
}

// -------------------------------------------------------------------------
// Registry store
// -------------------------------------------------------------------------
struct RegValue {
    uint32_t type = 1;        // REG_SZ
    std::string str;          // REG_SZ / REG_EXPAND_SZ
    uint32_t dword = 0;       // REG_DWORD
    std::vector<uint8_t> bin; // REG_BINARY and everything else
};

// Registry key paths and value names are case-insensitive on Windows.
struct CiLess {
    bool operator()(const std::string &a, const std::string &b) const {
        return os_strcasecmp(a.c_str(), b.c_str()) < 0;
    }
};
typedef std::map<std::string, RegValue, CiLess> RegValues;

std::map<std::string, RegValues, CiLess> &regstore() {
    static std::map<std::string, RegValues, CiLess> m;
    return m;
}
std::map<uint32_t, std::string> &regkeys() {
    static std::map<uint32_t, std::string> m;
    return m;
}
uint32_t g_next_hkey = 0x00030004;
bool g_registry_dirty = false;

const char *hive_name(uint32_t h) {
    switch (h) {
    case 0x80000000u:
        return "HKEY_CLASSES_ROOT";
    case 0x80000001u:
        return "HKEY_CURRENT_USER";
    case 0x80000002u:
        return "HKEY_LOCAL_MACHINE";
    case 0x80000003u:
        return "HKEY_USERS";
    case 0x80000005u:
        return "HKEY_CURRENT_CONFIG";
    default:
        return nullptr;
    }
}

std::string key_path(uint32_t hkey, const std::string &sub) {
    std::string base;
    if (const char *h = hive_name(hkey))
        base = h;
    else {
        auto it = regkeys().find(hkey);
        if (it == regkeys().end())
            return std::string();
        base = it->second;
    }
    if (sub.empty())
        return base;
    return base + "\\" + sub;
}

std::vector<uint8_t> hex_to_bytes(const std::string &s) {
    std::vector<uint8_t> out;
    for (size_t i = 0; i + 1 < s.size(); i += 2)
        out.push_back((uint8_t)strtol(s.substr(i, 2).c_str(), nullptr, 16));
    return out;
}

std::string bytes_to_hex(const std::vector<uint8_t> &b) {
    std::string out;
    char buf[3];
    for (uint8_t v : b) {
        snprintf(buf, sizeof buf, "%02x", v);
        out += buf;
    }
    return out;
}

} // namespace

std::string registry_path() {
    if (const char *e = recomp_env("REGISTRY"))
        return e;
    return host_state_file("registry.json");
}

// Load the profile registry into the guest key/value store and reset transient key handles.
// An absent file leaves defaults available through the normal registry shim behavior.
void registry_load() {
    regstore().clear();
    regkeys().clear();
    g_next_hkey = 0x00030004;
    g_registry_dirty = false;

    std::string path = registry_path();
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        LOGV("registry: %s does not exist yet, starting empty", path.c_str());
        return;
    }
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        text.append(buf, n);
    fclose(f);

    JParser p(text);
    JValue root = p.parse();
    if (!p.ok || root.kind != JValue::OBJ) {
        LOGW("registry: %s is not valid JSON, ignoring it", path.c_str());
        return;
    }
    for (const auto &key : root.obj) {
        if (key.second.kind != JValue::OBJ)
            continue;
        auto &values = regstore()[key.first];
        for (const auto &val : key.second.obj) {
            if (val.second.kind != JValue::OBJ)
                continue;
            RegValue rv;
            auto t = val.second.obj.find("type");
            if (t != val.second.obj.end() && t->second.kind == JValue::NUM)
                rv.type = (uint32_t)t->second.num;
            auto d = val.second.obj.find("data");
            if (d != val.second.obj.end()) {
                if (rv.type == 4 || rv.type == 5) {
                    rv.dword = d->second.kind == JValue::NUM
                                   ? (uint32_t)d->second.num
                                   : (uint32_t)strtoul(d->second.str.c_str(), nullptr, 0);
                } else if (rv.type == 1 || rv.type == 2) {
                    rv.str = d->second.str;
                } else {
                    rv.bin = hex_to_bytes(d->second.str);
                }
            }
            values[val.first] = rv;
        }
    }
    LOGV("registry: loaded %zu keys from %s", regstore().size(), path.c_str());
}

// Persist the registry when changed, creating the destination directories as needed.
// An open failure leaves the dirty flag set so a later flush can retry.
void registry_flush() {
    if (!g_registry_dirty)
        return;
    std::string path = registry_path();
    // Create the parent directory chain (build/recomp) if it is missing.
    size_t pos = 0;
    while ((pos = path.find('/', pos + 1)) != std::string::npos)
        os_mkdir(path.substr(0, pos).c_str());
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) {
        LOGW("registry: cannot write %s", path.c_str());
        return;
    }
    fprintf(f, "{\n");
    bool first_key = true;
    for (const auto &key : regstore()) {
        if (!first_key)
            fprintf(f, ",\n");
        first_key = false;
        fprintf(f, "  \"%s\": {\n", json_escape(key.first).c_str());
        bool first_val = true;
        for (const auto &val : key.second) {
            if (!first_val)
                fprintf(f, ",\n");
            first_val = false;
            const RegValue &rv = val.second;
            if (rv.type == 4 || rv.type == 5)
                fprintf(f, "    \"%s\": {\"type\": %u, \"data\": %u}",
                        json_escape(val.first).c_str(), rv.type, rv.dword);
            else if (rv.type == 1 || rv.type == 2)
                fprintf(f, "    \"%s\": {\"type\": %u, \"data\": \"%s\"}",
                        json_escape(val.first).c_str(), rv.type, json_escape(rv.str).c_str());
            else
                fprintf(f, "    \"%s\": {\"type\": %u, \"data\": \"%s\"}",
                        json_escape(val.first).c_str(), rv.type, bytes_to_hex(rv.bin).c_str());
        }
        fprintf(f, "\n  }");
    }
    fprintf(f, "\n}\n");
    fclose(f);
    g_registry_dirty = false;
}

std::string shell_folder_guest_path(uint32_t csidl, bool create) {
    const char *name;
    switch (csidl & 0xff) {
    case 0x05: // CSIDL_PERSONAL
        name = "Documents";
        break;
    case 0x1a: // CSIDL_APPDATA
    case 0x1c: // CSIDL_LOCAL_APPDATA
        name = "AppData";
        break;
    case 0x23: // CSIDL_COMMON_APPDATA
        name = "CommonAppData";
        break;
    case 0x26: // CSIDL_PROGRAM_FILES
        name = "Program Files";
        break;
    default:
        name = "Documents";
        break;
    }
    std::string guest = std::string(RECOMP_GUEST_ROOT) + "\\" + name;
    if (create) {
        std::string host = win32_host_path(guest, true);
        if (!host.empty())
            os_mkdir(host.c_str());
    }
    return guest;
}

namespace {

// -------------------------------------------------------------------------
// ADVAPI32
// -------------------------------------------------------------------------
void a_RegOpenKeyEx(X86 *c, uint32_t hkey, const std::string &sub, uint32_t presult) {
    std::string path = key_path(hkey, sub);
    if (path.empty()) {
        set_eax(c, 6);
        return;
    } // ERROR_INVALID_HANDLE
    // Predefined roots exist independently of serialized subkeys. Opening
    // one with a null/empty subkey returns that same predefined handle.
    if (sub.empty() && hive_name(hkey)) {
        if (presult)
            wr32(presult, hkey);
        set_eax(c, 0);
        return;
    }
    if (regstore().find(path) == regstore().end()) {
        LOGV("RegOpenKeyExA(%s): not found", path.c_str());
        set_eax(c, 2); // ERROR_FILE_NOT_FOUND
        return;
    }
    uint32_t h = g_next_hkey;
    g_next_hkey += 4;
    regkeys()[h] = path;
    if (presult)
        wr32(presult, h);
    set_eax(c, 0);
}

void a_RegOpenKeyA(X86 *c) {
    a_RegOpenKeyEx(c, arg(c, 0), gm_str(arg(c, 1), 512), arg(c, 2));
}
void a_RegOpenKeyExA(X86 *c) {
    a_RegOpenKeyEx(c, arg(c, 0), gm_str(arg(c, 1), 512), arg(c, 4));
}

void reg_create(X86 *c, const std::string &sub) {
    std::string path = key_path(arg(c, 0), sub);
    uint32_t presult = arg(c, 7), pdisp = arg(c, 8);
    if (path.empty()) {
        set_eax(c, 6);
        return;
    }
    bool existed = regstore().find(path) != regstore().end();
    if (!existed) {
        regstore()[path];
        g_registry_dirty = true;
    }
    uint32_t h = g_next_hkey;
    g_next_hkey += 4;
    regkeys()[h] = path;
    if (presult)
        wr32(presult, h);
    if (pdisp)
        wr32(pdisp, existed ? 2 : 1); // OPENED_EXISTING_KEY / CREATED_NEW_KEY
    set_eax(c, 0);
}

// The pre-Win32s spelling: no options, no access mask, no disposition. It
// creates or opens exactly as RegCreateKeyExA does, because the store has no
// notion of either.
void a_RegCreateKeyA(X86 *c) {
    std::string path = key_path(arg(c, 0), gm_str(arg(c, 1), 512));
    uint32_t presult = arg(c, 2);
    if (path.empty()) {
        set_eax(c, 6);
        return;
    }
    if (regstore().find(path) == regstore().end()) {
        regstore()[path];
        g_registry_dirty = true;
    }
    uint32_t h = g_next_hkey;
    g_next_hkey += 4;
    regkeys()[h] = path;
    if (presult)
        wr32(presult, h);
    set_eax(c, 0);
}

void a_RegCloseKey(X86 *c) {
    regkeys().erase(arg(c, 0));
    registry_flush();
    set_eax(c, 0);
}

// The backing store is UTF-8. W sizes are UTF-16 units for names and
// UTF-16 bytes (including NUL) for REG_SZ/REG_EXPAND_SZ data.
uint32_t reg_units(const std::string &s) {
    uint32_t n = 0;
    for (unsigned char ch : s)
        if ((ch & 0xc0) != 0x80)
            n += ch >= 0xf0 ? 2 : 1;
    return n;
}
uint32_t reg_value_size(const RegValue &rv, bool wide) {
    if (rv.type == 1 || rv.type == 2)
        return wide ? (reg_units(rv.str) + 1) * 2 : uint32_t(rv.str.size() + 1);
    return rv.type == 4 || rv.type == 5 ? 4 : uint32_t(rv.bin.size());
}
uint32_t reg_read_value(const RegValue &rv, bool wide, uint32_t type, uint32_t data,
                        uint32_t size) {
    if ((type && !gm_valid(type, 4)) || (size && !gm_valid(size, 4)) || (data && !size))
        return 87;
    uint32_t need = reg_value_size(rv, wide), have = size ? rd32(size) : 0;
    if (type)
        wr32(type, rv.type);
    if (size)
        wr32(size, need);
    if (!data)
        return 0;
    if (have < need)
        return 234;
    if (!gm_valid(data, need))
        return 87;
    if (rv.type == 1 || rv.type == 2) {
        if (wide)
            gm_put_wstr(data, rv.str, need / 2);
        else
            gm_put_str(data, rv.str.c_str(), need);
    } else if (rv.type == 4 || rv.type == 5)
        wr32(data, rv.dword);
    else if (need)
        memcpy(g_mem + data, rv.bin.data(), need);
    return 0;
}

void reg_query(X86 *c, const std::string &name, bool wide) {
    uint32_t hkey = arg(c, 0);
    uint32_t ptype = arg(c, 3), pdata = arg(c, 4), pcb = arg(c, 5);

    auto ki = regkeys().find(hkey);
    std::string path =
        ki != regkeys().end() ? ki->second : std::string(hive_name(hkey) ? hive_name(hkey) : "");
    if (path.empty()) {
        set_eax(c, 6);
        return;
    }
    auto si = regstore().find(path);
    if (si == regstore().end()) {
        set_eax(c, 2);
        return;
    }
    auto vi = si->second.find(name);
    if (vi == si->second.end()) {
        set_eax(c, 2);
        return;
    }

    set_eax(c, reg_read_value(vi->second, wide, ptype, pdata, pcb));
}

void reg_set(X86 *c, const std::string &name, bool wide) {
    uint32_t hkey = arg(c, 0);
    uint32_t type = arg(c, 3), pdata = arg(c, 4), cb = arg(c, 5);

    auto ki = regkeys().find(hkey);
    std::string path =
        ki != regkeys().end() ? ki->second : std::string(hive_name(hkey) ? hive_name(hkey) : "");
    if (path.empty()) {
        set_eax(c, 6);
        return;
    }

    RegValue rv;
    rv.type = type;
    if (type == 4 || type == 5) {
        rv.dword = cb >= 4 && pdata ? rd32(pdata) : 0;
    } else if (type == 1 || type == 2) {
        if ((wide && (cb & 1)) || (pdata && !gm_valid(pdata, cb))) {
            set_eax(c, 87);
            return;
        }
        rv.str = pdata ? (wide ? gm_wstr(pdata, cb / 2) : gm_str(pdata, cb)) : std::string();
    } else if (pdata) {
        rv.bin.assign(g_mem + pdata, g_mem + pdata + cb);
    }
    regstore()[path][name] = rv;
    g_registry_dirty = true;
    registry_flush();
    set_eax(c, 0);
}

void a_RegOpenKeyExW(X86 *c) {
    a_RegOpenKeyEx(c, arg(c, 0), gm_wstr(arg(c, 1)), arg(c, 4));
}
void a_RegCreateKeyExA(X86 *c) {
    reg_create(c, gm_str(arg(c, 1), 512));
}
void a_RegCreateKeyExW(X86 *c) {
    reg_create(c, gm_wstr(arg(c, 1)));
}
void a_RegQueryValueExA(X86 *c) {
    reg_query(c, gm_str(arg(c, 1), 256), false);
}
// SHLWAPI's registry helpers: open (or create) the key, read or write one
// value and close it, through the ADVAPI32 calls above on a scratch frame.
static uint32_t reg_call(X86 *c, void (*fn)(X86 *), std::initializer_list<uint32_t> args) {
    X86 t = *c;
    t.r[R_ESP] = c->r[R_ESP] - 96;
    uint32_t at = t.r[R_ESP] + 4;
    for (uint32_t a : args) {
        wr32(at, a);
        at += 4;
    }
    fn(&t);
    return t.r[R_EAX];
}
void a_RegOpenKeyExA(X86 *c);
void a_RegCloseKey(X86 *c);
void a_RegSetValueExA(X86 *c);
// SHGetValueA(hkey, subkey, value, &type, data, &size)
void s_SHGetValueA(X86 *c) {
    uint32_t key = heap_alloc(4, true);
    uint32_t rc = key ? reg_call(c, a_RegOpenKeyExA, {arg(c, 0), arg(c, 1), 0, 0x20019u, key}) : 8;
    if (rc == 0) {
        rc = reg_call(c, a_RegQueryValueExA,
                      {rd32(key), arg(c, 2), 0, arg(c, 3), arg(c, 4), arg(c, 5)});
        reg_call(c, a_RegCloseKey, {rd32(key)});
    }
    if (key)
        heap_free(key);
    set_eax(c, rc);
}
// SHSetValueA(hkey, subkey, value, type, data, size)
void s_SHSetValueA(X86 *c) {
    uint32_t key = heap_alloc(4, true);
    uint32_t rc =
        key ? reg_call(c, a_RegCreateKeyExA, {arg(c, 0), arg(c, 1), 0, 0, 0, 0xf003fu, 0, key, 0})
            : 8;
    if (rc == 0) {
        rc = reg_call(c, a_RegSetValueExA,
                      {rd32(key), arg(c, 2), 0, arg(c, 3), arg(c, 4), arg(c, 5)});
        reg_call(c, a_RegCloseKey, {rd32(key)});
    }
    if (key)
        heap_free(key);
    set_eax(c, rc);
}
// SHLWAPI's path helpers on a guest string, edited in place as Windows does.
void s_PathFileExistsA(X86 *c) {
    uint32_t p = arg(c, 0);
    set_eax(c, p && !win32_host_path_op(gm_str(p), WIN32_FILE_READ).empty() ? 1 : 0);
}
void s_PathRemoveArgsA(X86 *c) {
    uint32_t p = arg(c, 0);
    if (!p)
        return;
    std::string s = gm_str(p);
    bool quoted = false;
    size_t i = 0;
    for (; i < s.size(); ++i) {
        if (s[i] == '"')
            quoted = !quoted;
        else if (s[i] == ' ' && !quoted)
            break;
    }
    while (i > 0 && s[i - 1] == ' ')
        --i;
    wr8(p + uint32_t(i), 0);
}
void s_PathRemoveFileSpecA(X86 *c) {
    uint32_t p = arg(c, 0);
    std::string s = p ? gm_str(p) : std::string();
    size_t slash = s.find_last_of('\\');
    if (slash == std::string::npos) {
        set_eax(c, s.empty() ? 0 : (wr8(p, 0), 1));
        return;
    }
    // Keep the root's backslash: "C:\x" becomes "C:\", "\x" becomes "\".
    size_t cut = (slash == 2 && s.size() > 1 && s[1] == ':') || slash == 0 ? slash + 1 : slash;
    if (cut >= s.size()) {
        set_eax(c, 0);
        return;
    }
    wr8(p + uint32_t(cut), 0);
    set_eax(c, 1);
}
void s_PathUnquoteSpacesA(X86 *c) {
    uint32_t p = arg(c, 0);
    std::string s = p ? gm_str(p) : std::string();
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
        gm_put_str(p, s.substr(1, s.size() - 2).c_str(), uint32_t(s.size()));
}
void s_PathRemoveExtensionA(X86 *c) {
    uint32_t p = arg(c, 0);
    std::string s = p ? gm_str(p) : std::string();
    size_t dot = s.find_last_of('.'), slash = s.find_last_of('\\');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
        wr8(p + uint32_t(dot), 0);
}
void k_GetProcessVersion(X86 *c) {
    set_eax(c, 0x00040000); // Windows 4.0, which the games of the time expect
}

void a_RegQueryValueExW(X86 *c) {
    reg_query(c, gm_wstr(arg(c, 1)), true);
}
void a_RegSetValueExA(X86 *c) {
    reg_set(c, gm_str(arg(c, 1), 256), false);
}
void a_RegSetValueExW(X86 *c) {
    reg_set(c, gm_wstr(arg(c, 1)), true);
}

// Descendants may have been created in one call to RegCreateKeyEx. Enumerate
// each immediate child once, even when the store only holds its descendant.
std::vector<std::string> reg_children(const std::string &path) {
    std::set<std::string, CiLess> names;
    std::string prefix = path + "\\";
    for (const auto &kv : regstore()) {
        if (kv.first.size() > prefix.size() &&
            !os_strcasecmp(kv.first.substr(0, prefix.size()).c_str(), prefix.c_str())) {
            std::string tail = kv.first.substr(prefix.size());
            names.insert(tail.substr(0, tail.find('\\')));
        }
    }
    return {names.begin(), names.end()};
}
uint32_t reg_write_name(const std::string &name, uint32_t out, uint32_t len) {
    if (!len || !gm_valid(len, 4))
        return 87;
    uint32_t have = rd32(len), need = reg_units(name);
    wr32(len, need);
    if (!out || have <= need)
        return 234;
    if (!gm_valid(out, (need + 1) * 2))
        return 87;
    gm_put_wstr(out, name, have);
    return 0;
}
void a_RegEnumKeyExW(X86 *c) {
    std::string path = key_path(arg(c, 0), "");
    if (path.empty()) {
        set_eax(c, 6);
        return;
    }
    auto names = reg_children(path);
    if (arg(c, 1) >= names.size()) {
        set_eax(c, 259);
        return;
    }
    uint32_t hr = reg_write_name(names[arg(c, 1)], arg(c, 2), arg(c, 3));
    if (!hr && arg(c, 6))
        hr = reg_write_name("", arg(c, 5), arg(c, 6));
    if (!hr && arg(c, 7) && gm_valid(arg(c, 7), 8))
        wr64(arg(c, 7), 0);
    set_eax(c, hr);
}
void a_RegEnumValueW(X86 *c) {
    std::string path = key_path(arg(c, 0), "");
    if (path.empty()) {
        set_eax(c, 6);
        return;
    }
    auto it = regstore().find(path);
    if (it == regstore().end() || arg(c, 1) >= it->second.size()) {
        set_eax(c, 259);
        return;
    }
    auto value = it->second.begin();
    std::advance(value, arg(c, 1));
    uint32_t hr = reg_write_name(value->first, arg(c, 2), arg(c, 3));
    if (!hr)
        hr = reg_read_value(value->second, true, arg(c, 5), arg(c, 6), arg(c, 7));
    set_eax(c, hr);
}
// The ANSI enumerations: the same children and values, their names as
// bytes. `have` counts characters with room for the terminator.
uint32_t reg_write_name_a(const std::string &name, uint32_t out, uint32_t have, uint32_t len) {
    const uint32_t need = uint32_t(name.size());
    if (len)
        wr32(len, need);
    if (!out || have <= need)
        return 234; // ERROR_MORE_DATA
    if (!gm_valid(out, need + 1))
        return 87;
    gm_put_str(out, name.c_str(), need + 1);
    return 0;
}
void reg_enum_key_a(X86 *c, uint32_t out, uint32_t have, uint32_t len) {
    std::string path = key_path(arg(c, 0), "");
    if (path.empty()) {
        set_eax(c, 6);
        return;
    }
    auto names = reg_children(path);
    if (arg(c, 1) >= names.size()) {
        set_eax(c, 259); // ERROR_NO_MORE_ITEMS
        return;
    }
    set_eax(c, reg_write_name_a(names[arg(c, 1)], out, have, len));
}
// RegEnumKeyA(key, index, name, size): size is a value, not a pointer.
void a_RegEnumKeyA(X86 *c) {
    reg_enum_key_a(c, arg(c, 2), arg(c, 3), 0);
}
void a_RegEnumKeyExA(X86 *c) {
    const uint32_t len = arg(c, 3);
    if (!len || !gm_valid(len, 4)) {
        set_eax(c, 87);
        return;
    }
    reg_enum_key_a(c, arg(c, 2), rd32(len), len);
    if (!c->r[R_EAX] && arg(c, 6) && gm_valid(arg(c, 6), 4)) {
        if (arg(c, 5) && rd32(arg(c, 6)))
            wr8(arg(c, 5), 0);
        wr32(arg(c, 6), 0);
    }
    if (!c->r[R_EAX] && arg(c, 7) && gm_valid(arg(c, 7), 8))
        wr64(arg(c, 7), 0);
}
void a_RegEnumValueA(X86 *c) {
    std::string path = key_path(arg(c, 0), "");
    if (path.empty()) {
        set_eax(c, 6);
        return;
    }
    auto it = regstore().find(path);
    if (it == regstore().end() || arg(c, 1) >= it->second.size()) {
        set_eax(c, 259);
        return;
    }
    const uint32_t len = arg(c, 3);
    if (!len || !gm_valid(len, 4)) {
        set_eax(c, 87);
        return;
    }
    auto value = it->second.begin();
    std::advance(value, arg(c, 1));
    uint32_t hr = reg_write_name_a(value->first, arg(c, 2), rd32(len), len);
    if (!hr)
        hr = reg_read_value(value->second, false, arg(c, 5), arg(c, 6), arg(c, 7));
    set_eax(c, hr);
}
void a_RegQueryInfoKeyW(X86 *c) {
    std::string path = key_path(arg(c, 0), "");
    if (path.empty()) {
        set_eax(c, 6);
        return;
    }
    auto keys = reg_children(path);
    auto it = regstore().find(path);
    uint32_t maxkey = 0, maxname = 0, maxdata = 0, count = 0;
    for (const auto &name : keys)
        maxkey = std::max(maxkey, reg_units(name));
    if (it != regstore().end()) {
        count = uint32_t(it->second.size());
        for (const auto &v : it->second) {
            maxname = std::max(maxname, reg_units(v.first));
            maxdata = std::max(maxdata, reg_value_size(v.second, true));
        }
    }
    uint32_t hr = 0;
    if (arg(c, 2)) {
        if (arg(c, 1))
            hr = reg_write_name("", arg(c, 1), arg(c, 2));
        else
            wr32(arg(c, 2), 0);
    }
    uint32_t values[] = {uint32_t(keys.size()), maxkey, 0, count, maxname, maxdata, 0};
    for (int i = 0; i < 7; ++i)
        if (arg(c, i + 4))
            wr32(arg(c, i + 4), values[i]);
    if (arg(c, 11))
        wr64(arg(c, 11), 0);
    set_eax(c, hr);
}
void a_RegDeleteKeyW(X86 *c) {
    std::string path = key_path(arg(c, 0), gm_wstr(arg(c, 1)));
    if (path.empty()) {
        set_eax(c, 6);
        return;
    }
    if (!reg_children(path).empty()) {
        set_eax(c, 5);
        return;
    }
    if (!regstore().erase(path)) {
        set_eax(c, 2);
        return;
    }
    g_registry_dirty = true;
    set_eax(c, 0);
}
void a_RegDeleteValueW(X86 *c) {
    std::string path = key_path(arg(c, 0), "");
    if (path.empty()) {
        set_eax(c, 6);
        return;
    }
    auto it = regstore().find(path);
    if (it == regstore().end() || !it->second.erase(gm_wstr(arg(c, 1)))) {
        set_eax(c, 2);
        return;
    }
    g_registry_dirty = true;
    set_eax(c, 0);
}
void a_RegFlushKey(X86 *c) {
    if (key_path(arg(c, 0), "").empty()) {
        set_eax(c, 6);
        return;
    }
    registry_flush();
    set_eax(c, g_registry_dirty ? 5 : 0);
}
void a_RegDenied(X86 *c) {
    set_eax(c, 5);
}

// -------------------------------------------------------------------------
// GDI32
// -------------------------------------------------------------------------
void g_GetStockObject(X86 *c) {
    set_eax(c, 0x00031000 + arg(c, 0));
}

// -------------------------------------------------------------------------
// SHELL32 / ole32
// -------------------------------------------------------------------------
// SHGetSpecialFolderPathA(hwnd, path, csidl, create): the per-user folders a
// game keeps its settings and saves in.  They live under the guest root, so
// they resolve like every other game path (and the mod layer's file seam can
// redirect them); the folder is created when asked.
//
// SHGetFolderPathA(hwnd, csidl, hToken, dwFlags, pszPath) is the same folders
// in the HRESULT form, and CSIDL_FLAG_CREATE (0x8000) asks for one to exist.
void s_SHGetFolderPathA(X86 *c) {
    uint32_t csidl = arg(c, 1), buf = arg(c, 4);
    if (!buf) {
        set_eax(c, 0x80070057u); // E_INVALIDARG
        return;
    }
    std::string guest = shell_folder_guest_path(csidl, (csidl & 0x8000u) != 0);
    gm_put_str(buf, guest.c_str(), 260);
    set_eax(c, 0); // S_OK
}

void s_SHGetSpecialFolderPathA(X86 *c) {
    uint32_t buf = arg(c, 1);
    std::string guest = shell_folder_guest_path(arg(c, 2), arg(c, 3) != 0);
    if (!buf) {
        set_eax(c, 0);
        return;
    }
    gm_put_str(buf, guest.c_str(), 260);
    set_eax(c, 1);
}

void s_ShellExecuteA(X86 *c) {
    LOGW("ShellExecuteA(\"%s\", \"%s\"): nothing is launched from the runtime",
         gm_str(arg(c, 1), 64).c_str(), gm_str(arg(c, 2), 260).c_str());
    set_eax(c, 2); // ERROR_FILE_NOT_FOUND: the shell did not start anything
}

void o_CoInitialize(X86 *c) {
    set_eax(c, 0);
} // S_OK
void o_CoUninitialize(X86 *c) {
    set_eax(c, 0);
}

void o_CoTaskMemAlloc(X86 *c) {
    set_eax(c, heap_alloc(arg(c, 0)));
}
void o_CoTaskMemFree(X86 *c) {
    if (arg(c, 0))
        heap_free(arg(c, 0));
    set_eax(c, 0);
}
void o_IsEqualGUID(X86 *c) {
    uint32_t a = arg(c, 0), b = arg(c, 1);
    set_eax(c, a && b && gm_valid(a, 16) && gm_valid(b, 16) && !memcmp(g_mem + a, g_mem + b, 16));
}

// PROPVARIANT is sixteen bytes on x86: a two-byte VARTYPE, six reserved, and
// an eight-byte union. Clearing one means releasing whatever the union owns
// and then emptying it, and every PROPVARIANT the shims hand out is VT_EMPTY -
// a media event's value, a property nobody set - so emptying it is the whole
// of the work. A caller that never sees an owning variant cannot leak one.
//
// This is delay-loaded by Delphi's Media Foundation player, and an unresolved
// delay import does not fail quietly: the stub raises 0xC06D007F, which
// surfaces as an "external exception" dialog and takes the process with it.
const uint32_t PROPVARIANT_SIZE = 16;
void o_PropVariantClear(X86 *c) {
    const uint32_t pv = arg(c, 0);
    if (!pv || !gm_valid(pv, PROPVARIANT_SIZE)) {
        set_eax(c, 0x80070057u); // E_INVALIDARG
        return;
    }
    memset(g_mem + pv, 0, PROPVARIANT_SIZE);
    set_eax(c, 0);
}
void o_PropVariantCopy(X86 *c) {
    const uint32_t dst = arg(c, 0), src = arg(c, 1);
    if (!dst || !src || !gm_valid(dst, PROPVARIANT_SIZE) || !gm_valid(src, PROPVARIANT_SIZE)) {
        set_eax(c, 0x80070057u); // E_INVALIDARG
        return;
    }
    memmove(g_mem + dst, g_mem + src, PROPVARIANT_SIZE);
    set_eax(c, 0);
}

// -------------------------------------------------------------------------
// IMM32: no input method is attached.
// -------------------------------------------------------------------------
void i_ImmGetContext(X86 *c) {
    set_eax(c, 0);
}
void i_ImmReleaseContext(X86 *c) {
    set_eax(c, 1);
}
void i_ImmGetOpenStatus(X86 *c) {
    set_eax(c, 0);
}
void i_ImmSetOpenStatus(X86 *c) {
    set_eax(c, 1);
}
void i_ImmGetCompositionStringA(X86 *c) {
    set_eax(c, 0);
}
void i_ImmGetCandidateListA(X86 *c) {
    set_eax(c, 0);
}
void i_ImmSetCompositionWindow(X86 *c) {
    set_eax(c, 1);
}

// -------------------------------------------------------------------------
// WSOCK32: enough for startup probing; real networking is a later task.
// -------------------------------------------------------------------------
void w_WSAStartup(X86 *c) {
    uint32_t version = arg(c, 0), pdata = arg(c, 1);
    if (pdata) {
        memset(g_mem + pdata, 0, 400);
        wr16(pdata + 0, (uint16_t)version);
        wr16(pdata + 2, 0x0202);
        gm_put_str(pdata + 4, "pop-metal recomp sockets", 257);
        gm_put_str(pdata + 4 + 257, "Running", 129);
        wr16(pdata + 4 + 257 + 129, 32);       // iMaxSockets
        wr16(pdata + 4 + 257 + 129 + 2, 1024); // iMaxUdpDg
    }
    set_eax(c, 0);
}
void w_WSACleanup(X86 *c) {
    set_eax(c, 0);
}
void w_gethostname(X86 *c) {
    uint32_t buf = arg(c, 0), len = arg(c, 1);
    if (buf && len)
        gm_put_str(buf, RECOMP_GAME_ID, len);
    set_eax(c, 0);
}
void w_gethostbyname(X86 *c) {
    log_once("gethostbyname", "gethostbyname(\"%s\"): name resolution is not implemented",
             gm_str(arg(c, 0), 256).c_str());
    set_eax(c, 0);
}
// -------------------------------------------------------------------------
// WS2_32: Winsock is present and the network is down. A browser has no raw
// sockets, and a "success" of 0 from every call made Most Wanted's LAN Play
// wait on events nothing would signal (the game froze for 15-20 s). Every
// socket operation fails with WSAENETDOWN, as Windows does with no network.
// -------------------------------------------------------------------------
namespace {
constexpr uint32_t WSAENETDOWN_ = 10050, WSAHOST_NOT_FOUND_ = 11001;
constexpr uint32_t INVALID_SOCKET_ = 0xffffffffu, SOCKET_ERROR_ = 0xffffffffu;
thread_local uint32_t t_wsa_error = 0;
void ws2_fail(X86 *c, uint32_t result, uint32_t error = WSAENETDOWN_) {
    static bool told = false;
    if (!told) {
        told = true;
        log_msg(1, "WS2_32: networking is not available here; socket calls report WSAENETDOWN");
    }
    t_wsa_error = error;
    set_eax(c, result);
}
} // namespace
void s_WSAGetLastError(X86 *c) {
    set_eax(c, t_wsa_error);
}
void s_socket_down(X86 *c) {
    ws2_fail(c, INVALID_SOCKET_); // socket, accept
}
void s_socket_error(X86 *c) {
    ws2_fail(c, SOCKET_ERROR_); // bind, connect, send, recv, select, setsockopt, ...
}
void s_false(X86 *c) {
    ws2_fail(c, 0); // WSACreateEvent (WSA_INVALID_EVENT), WSASetEvent, WSAGetOverlappedResult, ...
}
void s_WSAWaitForMultipleEvents(X86 *c) {
    ws2_fail(c, 0xffffffffu); // WSA_WAIT_FAILED
}
void s_gethostbyname(X86 *c) {
    ws2_fail(c, 0, WSAHOST_NOT_FOUND_);
}
// (PNCB): no adapter. NRC_BRIDGE: the LAN adapter number is not valid. The
// result is returned and stored in ncb_retcode, as Netbios does.
void s_Netbios(X86 *c) {
    const uint32_t ncb = arg(c, 0);
    if (ncb && gm_valid(ncb, 2))
        wr8(ncb + 1, 0x23);
    set_eax(c, 0x23);
}

void w_inet_ntoa(X86 *c) {
    // The returned pointer is reused across calls, as the real inet_ntoa does.
    // heap_owns re-checks it because mem_init() invalidates the whole heap.
    static uint32_t buf = 0;
    if (!buf || !heap_owns(buf))
        buf = heap_alloc(32, true);
    uint32_t addr = arg(c, 0);
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%u.%u.%u.%u", addr & 0xff, (addr >> 8) & 0xff, (addr >> 16) & 0xff,
             (addr >> 24) & 0xff);
    if (buf)
        gm_put_str(buf, tmp, 32);
    set_eax(c, buf);
}

// -------------------------------------------------------------------------
// WINMM: clock, multimedia timers and mmio.
// -------------------------------------------------------------------------
struct MmTimer {
    uint32_t id = 0;
    uint32_t callback = 0; // a guest function, or an event handle in event mode
    uint32_t user = 0;
    uint32_t period = 0;
    uint32_t next_due = 0;
    bool periodic = false;
    bool alive = false;
    // TIME_CALLBACK_EVENT_SET / _PULSE: lpTimeProc is an event handle.
    bool event_mode = false;
    bool event_pulse = false;
};

std::map<uint32_t, MmTimer> &timers() {
    static std::map<uint32_t, MmTimer> m;
    return m;
}
uint32_t g_next_timer_id = 1;
bool g_mm_thread_mode = RECOMP_MM_TIMER_THREAD;
uint32_t g_mm_worker = 0, g_mm_entry = 0, g_mm_worker_generation = 0;
std::vector<uint32_t> g_mm_retired;
std::atomic<uint32_t> g_mm_generation{1}, g_mm_wake{0};
std::atomic<bool> g_mm_stopped{false};

uint32_t mm_clock() {
    // Boot hosts can temporarily install a counting source while the process
    // remains pinned. Timer deadlines always use the actual pin in that case.
    return host_time_source_is_pinned() ? host_pinned_clock_value() : host_millis();
}
void mm_fire_due(X86 *c, bool worker, uint32_t generation);
void mm_worker_entry(X86 *c) {
    const uint32_t generation = arg(c, 0);
    while (g_mm_generation.load(std::memory_order_acquire) == generation) {
        mm_fire_due(c, true, generation);
        if (timers().empty() || g_mm_generation.load(std::memory_order_acquire) != generation)
            break;
        const uint32_t now = mm_clock();
        uint32_t wait = 0x7fffffffu;
        for (const auto &entry : timers()) {
            const int32_t remaining = int32_t(entry.second.next_due - now);
            wait = std::min(wait, remaining > 0 ? uint32_t(remaining) : 0u);
        }
        // Advancing a pinned clock does not signal an OS event. Recheck it
        // without turning a frozen pin into elapsed guest time.
        if (host_time_source_is_pinned())
            wait = std::min(wait, 16u);
        const uint32_t wake = g_mm_wake.load(std::memory_order_acquire);
        guest_wait_objects(&wake, 1, false, wait);
    }
    set_eax(c, 0);
}

bool mm_ensure_worker() {
    if (g_mm_stopped.load(std::memory_order_acquire))
        return false;
    const uint32_t generation = g_mm_generation.load(std::memory_order_acquire);
    if (g_mm_worker && guest_runtime_thread_alive(g_mm_worker)) {
        if (g_mm_worker_generation == generation)
            return true;
        g_mm_retired.push_back(g_mm_worker);
    } else if (g_mm_worker)
        win32_close_handle(g_mm_worker);
    for (auto it = g_mm_retired.begin(); it != g_mm_retired.end();) {
        if (!guest_runtime_thread_alive(*it)) {
            win32_close_handle(*it);
            it = g_mm_retired.erase(it);
        } else
            ++it;
    }
    if (!g_mm_wake.load(std::memory_order_acquire))
        g_mm_wake.store(win32_create_event(false, false), std::memory_order_release);
    if (!g_mm_entry)
        g_mm_entry =
            imports_alloc_trampoline("runtime", "multimedia_timer_thread", mm_worker_entry, 1);
    if (!g_mm_wake.load(std::memory_order_acquire) || !g_mm_entry)
        return false;
    g_mm_worker_generation = generation;
    g_mm_worker = guest_runtime_thread_create(g_mm_entry, generation);
    return g_mm_worker != 0;
}

} // namespace

void host_stop_mm_timer_thread() {
    g_mm_stopped.store(true, std::memory_order_release);
    g_mm_generation.fetch_add(1, std::memory_order_acq_rel);
    guest_event_signal_from_host(g_mm_wake.load(std::memory_order_acquire));
}
void host_reset_mm_timers() {
    // win32_init discards all handles next; no old guest thread may survive it.
    g_mm_generation.fetch_add(1, std::memory_order_acq_rel);
    g_mm_wake.store(0, std::memory_order_release);
    g_mm_stopped.store(false, std::memory_order_release);
    g_mm_worker = g_mm_entry = g_mm_worker_generation = 0;
    g_mm_retired.clear();
    timers().clear();
    g_next_timer_id = 1;
    g_mm_thread_mode = RECOMP_MM_TIMER_THREAD;
}
void host_mm_timer_thread_for_test(bool enabled) {
    g_mm_thread_mode = enabled;
}

namespace {

void m_timeGetTime(X86 *c) {
    host_note_cadence("timeGetTime");
    set_eax(c, host_millis());
}
// Baton-free (imports.h ImportFreeShim): the same clock, read with no side effect.
bool mf_timeGetTime(X86 *c) {
    uint32_t now;
    if (!host_millis_quiet(&now))
        return false;
    set_eax(c, now);
    return true;
}

void m_timeSetEvent(X86 *c) {
    uint32_t delay = arg(c, 0), callback = arg(c, 2), user = arg(c, 3), flags = arg(c, 4);
    MmTimer t;
    t.id = g_next_timer_id++;
    t.callback = callback;
    t.user = user;
    t.period = delay ? delay : 1;
    t.periodic = (flags & 1) != 0; // TIME_PERIODIC
    t.next_due = mm_clock() + t.period;
    t.alive = true;
    uint32_t cb_mode = flags & 0x30;
    t.event_mode = cb_mode != 0; // TIME_CALLBACK_EVENT_SET/_PULSE
    t.event_pulse = cb_mode == 0x20;
    timers()[t.id] = t;
    if (g_mm_thread_mode) {
        g_mm_stopped.store(false, std::memory_order_release);
        if (t.period > 0x7fffffffu || !mm_ensure_worker()) {
            timers().erase(t.id);
            set_eax(c, 0);
            return;
        }
        win32_signal_event(g_mm_wake.load(std::memory_order_acquire), false);
    }
    LOGV("timeSetEvent(%u ms, %s, %s=%08x) -> id %u", delay, t.periodic ? "periodic" : "one-shot",
         t.event_mode ? "event" : "callback", callback, t.id);
    set_eax(c, t.id);
}

void m_timeKillEvent(X86 *c) {
    timers().erase(arg(c, 0));
    if (g_mm_thread_mode)
        win32_signal_event(g_mm_wake.load(std::memory_order_acquire), false);
    set_eax(c, 0); // TIMERR_NOERROR
}

void m_timeGetDevCaps(X86 *c) {
    uint32_t out = arg(c, 0);
    if (!out || arg(c, 1) < 8 || !gm_valid(out, 8)) {
        set_eax(c, 97);
        return;
    }
    wr32(out, 1);
    wr32(out + 4, 1000);
    set_eax(c, 0);
}

// No multiplayer, joystick or child processes: each reports "not there" with the
// documented failure value, so a game takes its no-device path with the stack
// balanced.
void m_keybd_event(X86 *c) {
    set_eax(c, 0);
}

void m_DirectPlayCreate(X86 *c) {
    uint32_t out = arg(c, 1);
    if (out && gm_valid(out, 4))
        wr32(out, 0);
    set_eax(c, 0x8877010Eu); // DPERR_UNAVAILABLE
}

// DirectPlayEnumerateA(callback, context): the TCP/IP service provider every
// Windows of the period had, so a game that counts providers at startup
// (and refuses to start with none) goes on. Creating a session still
// fails, with DPERR_UNAVAILABLE, in DirectPlayCreate above.
void m_DirectPlayEnumerateA(X86 *c) {
    static uint32_t guid = 0, name = 0;
    if (!guid) {
        // DPSPGUID_TCPIP {36E95EE0-8577-11CF-960C-0080C7534E82}
        static const uint8_t tcpip[16] = {0xe0, 0x5e, 0xe9, 0x36, 0x77, 0x85, 0xcf, 0x11,
                                          0x96, 0x0c, 0x00, 0x80, 0xc7, 0x53, 0x4e, 0x82};
        static const char label[] = "Internet TCP/IP Connection For DirectPlay";
        guid = heap_alloc(16 + sizeof label, true);
        if (guid) {
            memcpy(gm_ptr(guid), tcpip, 16);
            name = guid + 16;
            memcpy(gm_ptr(name), label, sizeof label);
        }
    }
    const uint32_t cb = arg(c, 0), ctx = arg(c, 1);
    if (cb && guid) {
        const uint32_t args[5] = {guid, name, 5, 0, ctx}; // DirectX 5
        guest_call(c, cb, args, 5);
    }
    set_eax(c, 0); // DP_OK
}

void m_joy_unplugged(X86 *c) {
    set_eax(c, 167); // JOYERR_UNPLUGGED
}

void m_WinExec(X86 *c) {
    set_eax(c, 2); // ERROR_FILE_NOT_FOUND
}

// [processes] (game.toml): pairs of a program path, lower case and '/'
// separated, and how the kit answers for it.
#ifndef RECOMP_PROCESSES
#define RECOMP_PROCESSES {0}
#endif
static const char *const k_processes[] = RECOMP_PROCESSES;
// Exit codes of the answered processes, by process handle.
static std::map<uint32_t, uint32_t> &answered_processes() {
    static std::map<uint32_t, uint32_t> m;
    return m;
}
static const char *process_answer(const std::string &program) {
    const std::string rel = lower_ascii(normalised_relative(program));
    for (size_t i = 0; k_processes[i] && k_processes[i + 1]; i += 2)
        if (rel == lower_ascii(normalised_relative(k_processes[i])))
            return k_processes[i + 1];
    return nullptr;
}

// CreateProcessA(application, command line, ..., startup info, process info):
// no program but the game runs here. A program game.toml lists in
// [processes] is answered without running: "first_argument" hands back a
// process that has already exited (its handles are signalled events, so a
// wait returns at once) with the first number on its command line as the
// exit code. Anything else fails as a missing file, and the log says what
// the game wanted to run.
void m_CreateProcessA(X86 *c) {
    const std::string app = arg(c, 0) ? gm_str(arg(c, 0)) : "";
    const std::string line = arg(c, 1) ? gm_str(arg(c, 1)) : "";
    std::string program = app, rest;
    {
        size_t at = 0;
        while (at < line.size() && line[at] == ' ')
            ++at;
        size_t end;
        std::string first;
        if (at < line.size() && line[at] == '"') {
            end = line.find('"', at + 1);
            first =
                line.substr(at + 1, end == std::string::npos ? std::string::npos : end - at - 1);
            end = end == std::string::npos ? line.size() : end + 1;
        } else {
            end = line.find(' ', at);
            if (end == std::string::npos)
                end = line.size();
            first = line.substr(at, end - at);
        }
        if (program.empty())
            program = first;
        rest = line.substr(end);
    }
    const char *how = program.empty() ? nullptr : process_answer(program);
    const uint32_t info = arg(c, 9);
    if (how && !strcmp(how, "first_argument") && info && gm_valid(info, 16)) {
        uint32_t code = 0;
        size_t d = rest.find_first_of("0123456789");
        if (d != std::string::npos)
            code = (uint32_t)strtoul(rest.c_str() + d, nullptr, 10);
        const uint32_t process = win32_create_event(true, true);
        const uint32_t thread = win32_create_event(true, true);
        answered_processes()[process] = code;
        static uint32_t next_id = 0x400;
        wr32(info, process);
        wr32(info + 4, thread);
        wr32(info + 8, next_id);
        wr32(info + 12, next_id + 4);
        next_id += 8;
        LOGW("CreateProcessA(\"%s\"): [processes] answers it without running it: "
             "exited with %u",
             line.c_str(), code);
        set_eax(c, 1);
        return;
    }
    LOGW("CreateProcessA(\"%s\", \"%s\"): no other programs run here", app.c_str(), line.c_str());
    set_last_error(2); // ERROR_FILE_NOT_FOUND
    set_eax(c, 0);
}

// No process is ever started (WinExec fails), so no handle names one.
void m_GetExitCodeProcess(X86 *c) {
    auto it = answered_processes().find(arg(c, 0));
    if (it != answered_processes().end() && arg(c, 1) && gm_valid(arg(c, 1), 4)) {
        wr32(arg(c, 1), it->second);
        set_eax(c, 1);
        return;
    }
    set_last_error(6); // ERROR_INVALID_HANDLE
    set_eax(c, 0);
}

void m_timeBeginPeriod(X86 *c) {
    set_eax(c, 0);
}
void m_timeEndPeriod(X86 *c) {
    set_eax(c, 0);
}

// mmio: a file on the same case-insensitive file layer as CreateFileA, or a
// block of guest memory (FOURCC_MEM, how a game reads a wave it already
// loaded from its own archive). Both are read at a position the handle keeps,
// so RIFF chunks (mmioDescend/mmioAscend) and the buffered reads a guest does
// through mmioGetInfo/mmioAdvance/mmioSetInfo work on either.
struct MmioFile {
    FILE *fp = nullptr;
    std::string path;
    bool writable = false;
    bool mem = false; // FOURCC_MEM: the bytes are at mem_base
    uint32_t mem_base = 0, mem_size = 0;
    uint32_t pos = 0;                            // where the next read or write starts
    uint32_t buf = 0, buf_size = 0, buf_off = 0; // guest I/O buffer (files)
};
std::map<uint32_t, MmioFile> &mmios() {
    static std::map<uint32_t, MmioFile> m;
    return m;
}
uint32_t g_next_mmio = 0x00040004;

constexpr uint32_t kMmioInfoSize = 72;       // MMIOINFO
constexpr uint32_t kFourccMem = 0x204d454du; // 'MEM '
constexpr uint32_t kMmioErrChunkNotFound = 265;

uint32_t mmio_size(MmioFile &f) {
    if (f.mem)
        return f.mem_size;
    long here = ftell(f.fp);
    fseek(f.fp, 0, SEEK_END);
    long end = ftell(f.fp);
    fseek(f.fp, here, SEEK_SET);
    return end < 0 ? 0 : (uint32_t)end;
}
// Reads up to n bytes at the handle's position into guest memory.
uint32_t mmio_read(MmioFile &f, uint32_t dst, uint32_t n) {
    if (f.mem) {
        n = f.pos >= f.mem_size ? 0 : std::min(n, f.mem_size - f.pos);
        if (n)
            memmove(g_mem + dst, g_mem + f.mem_base + f.pos, n);
        f.pos += n;
        return n;
    }
    if (fseek(f.fp, f.pos, SEEK_SET) != 0)
        return 0;
    uint32_t got = (uint32_t)fread(g_mem + dst, 1, n, f.fp);
    f.pos += got;
    return got;
}
bool mmio_u32(MmioFile &f, uint32_t *v) {
    uint8_t b[4];
    if (f.mem) {
        if (f.pos + 4 > f.mem_size)
            return false;
        memcpy(b, g_mem + f.mem_base + f.pos, 4);
    } else if (fseek(f.fp, f.pos, SEEK_SET) != 0 || fread(b, 1, 4, f.fp) != 4) {
        return false;
    }
    f.pos += 4;
    *v = b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t)b[3] << 24);
    return true;
}

void m_mmioOpenA(X86 *c) {
    uint32_t pinfo = arg(c, 1), flags = arg(c, 2);
    bool write = (flags & 0x00000001) != 0;     // MMIO_WRITE
    bool readwrite = (flags & 0x00000002) != 0; // MMIO_READWRITE
    bool create = (flags & 0x00001000) != 0;    // MMIO_CREATE
    if (pinfo && !gm_valid(pinfo, kMmioInfoSize))
        pinfo = 0;
    if (pinfo && rd32(pinfo + 4) == kFourccMem) {
        // A memory file: cchBuffer bytes at pchBuffer.
        MmioFile f;
        f.mem = true;
        f.mem_size = rd32(pinfo + 20);
        f.mem_base = rd32(pinfo + 24);
        f.writable = write || readwrite;
        if (!f.mem_base || !gm_valid(f.mem_base, f.mem_size)) {
            wr32(pinfo + 12, 257); // MMIOERR_OUTOFMEMORY
            set_eax(c, 0);
            return;
        }
        uint32_t h = g_next_mmio;
        g_next_mmio += 4;
        mmios()[h] = f;
        wr32(pinfo + 12, 0);
        wr32(pinfo + 68, h);
        set_eax(c, h);
        return;
    }
    std::string name = gm_str(arg(c, 0), 260);
    std::string host = win32_host_path(name, write || readwrite || create);
    if (host.empty()) {
        LOGV("mmioOpenA(%s): not found", name.c_str());
        if (pinfo)
            wr32(pinfo + 12, 258); // MMIOINFO.wErrorRet = MMIOERR_FILENOTFOUND
        set_eax(c, 0);
        return;
    }
    const char *mode = create      ? (readwrite ? "w+b" : "wb")
                       : readwrite ? "r+b"
                       : write     ? "r+b"
                                   : "rb";
    FILE *fp = fopen(host.c_str(), mode);
    if (!fp) {
        LOGV("mmioOpenA(%s, mode %s): open failed", name.c_str(), mode);
        if (pinfo)
            wr32(pinfo + 12, 262); // MMIOERR_CANNOTOPEN
        set_eax(c, 0);
        return;
    }
    if (create || write || readwrite)
        win32_invalidate_dir_cache();
    uint32_t h = g_next_mmio;
    g_next_mmio += 4;
    MmioFile f;
    f.fp = fp;
    f.path = host;
    f.writable = write || readwrite || create;
    mmios()[h] = f;
    if (pinfo) {
        wr32(pinfo + 12, 0);
        wr32(pinfo + 68, h);
    }
    set_eax(c, h);
}

void m_mmioWrite(X86 *c) {
    auto it = mmios().find(arg(c, 0));
    uint32_t buf = arg(c, 1), n = arg(c, 2);
    if (it == mmios().end() || !it->second.writable || !gm_valid(buf, n)) {
        set_eax(c, 0xffffffffu);
        return;
    }
    MmioFile &f = it->second;
    if (f.mem) {
        n = f.pos >= f.mem_size ? 0 : std::min(n, f.mem_size - f.pos);
        memmove(g_mem + f.mem_base + f.pos, g_mem + buf, n);
        f.pos += n;
        set_eax(c, n);
        return;
    }
    fseek(f.fp, f.pos, SEEK_SET);
    uint32_t put = (uint32_t)fwrite(g_mem + buf, 1, n, f.fp);
    f.pos += put;
    set_eax(c, put);
}

void m_mmioFlush(X86 *c) {
    auto it = mmios().find(arg(c, 0));
    if (it != mmios().end() && it->second.fp)
        fflush(it->second.fp);
    set_eax(c, 0);
}

void m_mmioRead(X86 *c) {
    auto it = mmios().find(arg(c, 0));
    uint32_t buf = arg(c, 1), n = arg(c, 2);
    if (it == mmios().end() || !gm_valid(buf, n)) {
        set_eax(c, 0xffffffffu);
        return;
    }
    set_eax(c, mmio_read(it->second, buf, n));
}

void m_mmioSeek(X86 *c) {
    auto it = mmios().find(arg(c, 0));
    int32_t off = (int32_t)arg(c, 1);
    uint32_t origin = arg(c, 2);
    if (it == mmios().end()) {
        set_eax(c, 0xffffffffu);
        return;
    }
    MmioFile &f = it->second;
    int64_t base = origin == 1 ? f.pos : origin == 2 ? mmio_size(f) : 0;
    int64_t to = base + off;
    if (to < 0) {
        set_eax(c, 0xffffffffu);
        return;
    }
    f.pos = (uint32_t)to;
    set_eax(c, f.pos);
}

void m_mmioClose(X86 *c) {
    auto it = mmios().find(arg(c, 0));
    if (it != mmios().end()) {
        if (it->second.fp)
            fclose(it->second.fp);
        if (it->second.buf)
            heap_free(it->second.buf);
        mmios().erase(it);
    }
    set_eax(c, 0);
}

void m_mmioSetBuffer(X86 *c) {
    set_eax(c, 0);
} // MMSYSERR_NOERROR

// Fills the guest I/O buffer of a file from its position; a memory file's
// buffer is its own memory.
void mmio_fill(MmioFile &f) {
    if (f.mem)
        return;
    if (!f.buf) {
        f.buf_size = 0x2000;
        f.buf = heap_alloc(f.buf_size, true);
    }
    f.buf_off = f.pos;
    if (f.buf)
        mmio_read(f, f.buf, f.buf_size);
    f.pos = f.buf_off; // reading the buffer moves pchNext, not the file
}
// The MMIOINFO a guest reads buffered bytes through: pchBuffer, pchNext,
// pchEndRead and the offsets.
void mmio_put_info(MmioFile &f, uint32_t h, uint32_t p) {
    for (uint32_t i = 0; i < kMmioInfoSize; i += 4)
        wr32(p + i, 0);
    if (f.mem) {
        wr32(p + 4, kFourccMem);
        wr32(p + 20, f.mem_size);
        wr32(p + 24, f.mem_base);
        wr32(p + 28, f.mem_base + std::min(f.pos, f.mem_size));
        wr32(p + 32, f.mem_base + f.mem_size);
        wr32(p + 36, f.mem_base + f.mem_size);
        wr32(p + 44, f.mem_size);
    } else {
        uint32_t valid = 0;
        if (f.buf) {
            uint32_t size = mmio_size(f);
            valid = f.buf_off >= size ? 0 : std::min(f.buf_size, size - f.buf_off);
        }
        wr32(p + 4, 0x20534f44u); // 'DOS '
        wr32(p + 20, f.buf_size);
        wr32(p + 24, f.buf);
        wr32(p + 28, f.buf + (f.pos - f.buf_off));
        wr32(p + 32, f.buf + valid);
        wr32(p + 36, f.buf + f.buf_size);
        wr32(p + 40, f.buf_off);
        wr32(p + 44, f.buf_off + valid);
    }
    wr32(p + 68, h);
}
// Takes back where the guest got to in the buffer (pchNext).
void mmio_take_info(MmioFile &f, uint32_t p) {
    uint32_t next = rd32(p + 28);
    if (f.mem) {
        if (next >= f.mem_base && next <= f.mem_base + f.mem_size)
            f.pos = next - f.mem_base;
    } else if (f.buf && next >= f.buf && next <= f.buf + f.buf_size) {
        f.pos = f.buf_off + (next - f.buf);
    }
}

void m_mmioGetInfo(X86 *c) {
    auto it = mmios().find(arg(c, 0));
    uint32_t p = arg(c, 1);
    if (it == mmios().end() || !p || !gm_valid(p, kMmioInfoSize)) {
        set_eax(c, 11); // MMSYSERR_INVALPARAM
        return;
    }
    MmioFile &f = it->second;
    if (!f.mem && (!f.buf || f.pos < f.buf_off || f.pos >= f.buf_off + f.buf_size))
        mmio_fill(f);
    mmio_put_info(f, it->first, p);
    set_eax(c, 0);
}

void m_mmioSetInfo(X86 *c) {
    auto it = mmios().find(arg(c, 0));
    uint32_t p = arg(c, 1);
    if (it == mmios().end() || !p || !gm_valid(p, kMmioInfoSize)) {
        set_eax(c, 11);
        return;
    }
    mmio_take_info(it->second, p);
    set_eax(c, 0);
}

// mmioAdvance(h, info, MMIO_READ): the next buffer's worth. A memory file has
// no more than it had, so pchNext == pchEndRead tells the guest it is at the end.
void m_mmioAdvance(X86 *c) {
    auto it = mmios().find(arg(c, 0));
    uint32_t p = arg(c, 1);
    if (it == mmios().end()) {
        set_eax(c, 5); // MMSYSERR_INVALHANDLE
        return;
    }
    MmioFile &f = it->second;
    if (p && gm_valid(p, kMmioInfoSize)) {
        mmio_take_info(f, p);
        if (!f.mem)
            mmio_fill(f);
        mmio_put_info(f, it->first, p);
    }
    set_eax(c, 0);
}

// mmioDescend(h, chunk, parent, flags): MMCKINFO is ckid, cksize, fccType,
// dwDataOffset, dwFlags. MMIO_FINDCHUNK/FINDRIFF/FINDLIST search for the id
// (and form type) the guest filled in, within the parent when there is one.
void m_mmioDescend(X86 *c) {
    auto it = mmios().find(arg(c, 0));
    uint32_t ck = arg(c, 1), parent = arg(c, 2), flags = arg(c, 3);
    if (it == mmios().end() || !ck || !gm_valid(ck, 20)) {
        set_eax(c, kMmioErrChunkNotFound);
        return;
    }
    MmioFile &f = it->second;
    const uint32_t RIFF = 0x46464952u, LIST = 0x5453494cu;
    const bool find_chunk = flags & 0x10, find_riff = flags & 0x20, find_list = flags & 0x40;
    const uint32_t want_id = rd32(ck), want_type = rd32(ck + 8);
    uint32_t end = 0xffffffffu;
    if (parent && gm_valid(parent, 20))
        end = rd32(parent + 12) + rd32(parent + 4);
    for (;;) {
        const uint32_t at = f.pos;
        uint32_t id = 0, size = 0, type = 0;
        if (at + 8 > end || !mmio_u32(f, &id) || !mmio_u32(f, &size)) {
            f.pos = at;
            set_eax(c, kMmioErrChunkNotFound);
            return;
        }
        const bool group = id == RIFF || id == LIST;
        if (group && !mmio_u32(f, &type)) {
            f.pos = at;
            set_eax(c, kMmioErrChunkNotFound);
            return;
        }
        bool match = find_riff    ? (id == RIFF && type == want_type)
                     : find_list  ? (id == LIST && type == want_type)
                     : find_chunk ? id == want_id
                                  : true;
        if (match) {
            wr32(ck, id);
            wr32(ck + 4, size);
            wr32(ck + 8, group ? type : 0);
            wr32(ck + 12, at + 8);
            wr32(ck + 16, 0);
            f.pos = at + 8 + (group ? 4 : 0);
            set_eax(c, 0);
            return;
        }
        f.pos = at + 8 + size + (size & 1);
    }
}

// mmioAscend(h, chunk, flags): past the chunk (and its pad byte).
void m_mmioAscend(X86 *c) {
    auto it = mmios().find(arg(c, 0));
    uint32_t ck = arg(c, 1);
    if (it == mmios().end() || !ck || !gm_valid(ck, 20)) {
        set_eax(c, kMmioErrChunkNotFound);
        return;
    }
    const uint32_t size = rd32(ck + 4);
    it->second.pos = rd32(ck + 12) + size + (size & 1);
    set_eax(c, 0);
}

// ---------------------------------------------------------------------------
// MIDI out.
//
// The game's music is MIDI through a SoundFont. 0x575e40 walks the midiOut
// devices, calls midiOutGetDevCapsA on each, and compares the first nine
// characters of szPname against "SoundFont" at 0x5eb5b0; if no device matches
// it returns -1 and there is no music. It then opens that device with a null
// callback, sends a twelve-byte sysex through midiOutPrepareHeader and
// midiOutLongMsg, and drives the music note by note with midiOutShortMsg
// (0x576140 is its all-notes-off: control change 0x7b on channel 0).
//
// So the device this reports has to be named the way the game is looking for,
// and the bank it plays is Sound/POPFIGHT.SF2 next to the executable.
// ---------------------------------------------------------------------------
const uint32_t MMSYSERR_NOERROR = 0;
const uint32_t MMSYSERR_BADDEVICEID = 2;
const uint32_t MMSYSERR_INVALPARAM = 11;
const uint32_t MMSYSERR_NODRIVER = 6;
const uint32_t MIDIERR_UNPREPARED = 64;

// MIDIOUTCAPSA: wMid, wPid, vDriverVersion, szPname[32], wTechnology, wVoices,
// wNotes, wChannelMask, dwSupport. Fifty-two bytes, which is the 0x34 the game
// passes.
const uint32_t MIDIOUTCAPSA_SIZE = 52;
const uint16_t MOD_SWSYNTH = 7;

// MIDIHDR: lpData, dwBufferLength, dwBytesRecorded, dwUser, dwFlags, lpNext,
// reserved, dwOffset, dwReserved[8]. Sixty-four bytes.
const uint32_t MIDIHDR_SIZE = 64;
const uint32_t MHDR_OFF_lpData = 0, MHDR_OFF_dwBufferLength = 4;
const uint32_t MHDR_OFF_dwUser = 12, MHDR_OFF_dwFlags = 16;
const uint32_t MHDR_DONE = 0x1, MHDR_PREPARED = 0x2, MHDR_INQUEUE = 0x4;

// The one open device. The game opens exactly one; the handle is a token
// rather than an index so a stale one is caught rather than followed.
const uint32_t MIDI_HANDLE = 0x4d494449u; // 'MIDI'
struct MidiOut {
    bool open = false;
    bool synth = false;    // the host has a synth; false means silence
    uint32_t callback = 0; // guest function, 0 for CALLBACK_NULL
    uint32_t instance = 0;
    uint32_t flags = 0;
    uint32_t shorts = 0, sysexes = 0;
};
MidiOut &midi() {
    static MidiOut m;
    return m;
}

// Where the bank lives. A game that ships its own never names it -
// SFMAN32.DLL would have - so the path is the one the retail install uses,
// resolved through the file shim so it follows whatever root this run was
// given. A game with no bank of its own played through Windows' General MIDI
// synthesizer, which cannot be redistributed; it gets the kit's bundled
// General MIDI bank instead (third_party/soundfonts/generaluser-gs).
std::string midi_soundfont_path() {
    static const char *candidates[] = {
        "Sound\\POPFIGHT.SF2",
        "sound\\popfight.sf2",
        "POPFIGHT.SF2",
    };
    for (const char *g : candidates) {
        std::string host = win32_host_path(g);
        if (host.empty())
            continue;
        OsStat st;
        if (os_stat(host.c_str(), &st) == 0 && st.is_regular)
            return host;
    }
    const std::string bundled = host_resource("general-midi.sf2");
    OsStat st;
    if (!bundled.empty() && os_stat(bundled.c_str(), &st) == 0 && st.is_regular)
        return bundled;
    return std::string();
}

void m_midiOutGetNumDevs(X86 *c) {
    set_eax(c, 1);
}
void m_auxGetNumDevs(X86 *c) {
    set_eax(c, 0);
} // no aux devices

void m_midiOutGetDevCapsA(X86 *c) {
    uint32_t id = arg(c, 0), out = arg(c, 1), size = arg(c, 2);
    // MIDI_MAPPER is (UINT)-1 and names the system's default device, which
    // here is the only device there is.
    if (id != 0 && id != 0xffffffffu) {
        set_eax(c, MMSYSERR_BADDEVICEID);
        return;
    }
    if (!out || !size) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }
    uint32_t n = size < MIDIOUTCAPSA_SIZE ? size : MIDIOUTCAPSA_SIZE;
    if (!gm_valid(out, n)) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }

    uint8_t caps[MIDIOUTCAPSA_SIZE];
    memset(caps, 0, sizeof caps);
    // The name is the whole point: the game accepts a device only if its first
    // nine characters are "SoundFont".
    const char *name = "SoundFont Synth";
    memcpy(caps + 8, name, strlen(name));
    caps[40] = (uint8_t)(MOD_SWSYNTH & 0xff); // wTechnology
    caps[41] = (uint8_t)(MOD_SWSYNTH >> 8);
    caps[42] = 32;
    caps[43] = 0; // wVoices
    caps[44] = 32;
    caps[45] = 0; // wNotes
    caps[46] = 0xff;
    caps[47] = 0xff; // wChannelMask: all sixteen
    for (uint32_t i = 0; i < n; ++i)
        wr8(out + i, caps[i]);
    set_eax(c, MMSYSERR_NOERROR);
}

// Open the supported MIDI output and publish the host synth prepared before guest startup.
// Avoid parsing sound banks while holding the guest scheduler baton, which would stall every worker.
void m_midiOutOpen(X86 *c) {
    uint32_t out = arg(c, 0), id = arg(c, 1);
    uint32_t callback = arg(c, 2), instance = arg(c, 3), flags = arg(c, 4);
    if (!out || !gm_valid(out, 4)) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }
    if (id != 0 && id != 0xffffffffu) {
        set_eax(c, MMSYSERR_BADDEVICEID);
        return;
    }

    std::string sf2 = midi_soundfont_path();
    MidiOut &m = midi();

    // This runs on a guest thread, which holds the scheduler baton for the
    // whole call, so every other guest thread is stopped until it returns.
    // The host builds its synth before the guest starts and this call only
    // publishes it, so the measurement below should always read zero. It is
    // kept because it is the cheap guard against that changing: if a host ever
    // parses a bank here instead, the game freezes at the moment the music
    // starts with nothing anywhere to say why, and this turns that into a line.
    uint32_t before = host_millis();
    m.synth = host_midi_open(sf2.empty() ? nullptr : sf2.c_str()) != 0;
    uint32_t took = host_millis() - before;
    // Two milliseconds, not fifty. The expected reading is zero, so the
    // threshold has to be tight enough to catch the mistake that can actually
    // happen now - a parse moving back into the open - rather than only a
    // repeat of the one that was designed out. A twenty-millisecond parse
    // stutters every time the music starts and would sail under fifty.
    if (took > 2) {
        LOGW("midiOutOpen: the host took %u ms to open the synth, and it was "
             "holding the scheduler baton for all of it - every guest thread "
             "was stopped. This call should publish a synth that already "
             "exists; whatever it is doing belongs in host_midi_startup, "
             "before the guest runs",
             took);
    }
    // A host with no synth is not a reason to fail the open. The game has one
    // MIDI path and no fallback: refusing here loses the music and nothing
    // else, and a device that accepts messages and plays nothing is what a
    // silent build should look like.
    if (!m.synth) {
        log_once("midiOutOpen",
                 "midiOutOpen: the host has no synth%s, so the music is "
                 "accepted and not heard",
                 sf2.empty() ? " and Sound/POPFIGHT.SF2 was not found" : "");
    } else {
        LOGW("midiOutOpen: SoundFont synth open on %s", sf2.c_str());
    }
    m.open = true;
    // CALLBACK_FUNCTION is 0x30000 in fdwOpen. The game passes zero, so this
    // is here to be right rather than because it is used.
    m.callback = (flags & 0x70000u) == 0x30000u ? callback : 0;
    m.instance = instance;
    m.flags = flags;
    m.shorts = m.sysexes = 0;
    wr32(out, MIDI_HANDLE);
    set_eax(c, MMSYSERR_NOERROR);
}

void m_midiOutClose(X86 *c) {
    MidiOut &m = midi();
    if (arg(c, 0) != MIDI_HANDLE || !m.open) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }
    host_midi_close();
    LOGV("midiOutClose: %u short messages and %u sysexes were sent", m.shorts, m.sysexes);
    m = MidiOut();
    set_eax(c, MMSYSERR_NOERROR);
}

void m_midiOutReset(X86 *c) {
    if (arg(c, 0) != MIDI_HANDLE || !midi().open) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }
    host_midi_reset();
    set_eax(c, MMSYSERR_NOERROR);
}

void m_midiOutShortMsg(X86 *c) {
    MidiOut &m = midi();
    if (arg(c, 0) != MIDI_HANDLE || !m.open) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }
    ++m.shorts;
    host_midi_short(arg(c, 1));
    set_eax(c, MMSYSERR_NOERROR);
}

void m_midiOutPrepareHeader(X86 *c) {
    uint32_t hdr = arg(c, 1), size = arg(c, 2);
    if (arg(c, 0) != MIDI_HANDLE || !midi().open) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }
    if (!hdr || size < MIDIHDR_SIZE || !gm_valid(hdr, MIDIHDR_SIZE)) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }
    // Preparing is page-locking the buffer on Windows. There is nothing to
    // lock here, but the flag has to be set: midiOutLongMsg refuses a header
    // that does not carry it, and so does this one.
    wr32(hdr + MHDR_OFF_dwFlags, (rd32(hdr + MHDR_OFF_dwFlags) | MHDR_PREPARED) & ~MHDR_DONE);
    set_eax(c, MMSYSERR_NOERROR);
}

void m_midiOutUnprepareHeader(X86 *c) {
    uint32_t hdr = arg(c, 1), size = arg(c, 2);
    if (arg(c, 0) != MIDI_HANDLE || !midi().open) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }
    if (!hdr || size < MIDIHDR_SIZE || !gm_valid(hdr, MIDIHDR_SIZE)) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }
    uint32_t flags = rd32(hdr + MHDR_OFF_dwFlags);
    // A header still in the queue may not be unprepared; nothing here queues,
    // so that can only happen if the guest never let go of one.
    if (flags & MHDR_INQUEUE) {
        set_eax(c, 65 /* MIDIERR_STILLPLAYING */);
        return;
    }
    wr32(hdr + MHDR_OFF_dwFlags, flags & ~MHDR_PREPARED);
    set_eax(c, MMSYSERR_NOERROR);
}

void m_midiOutLongMsg(X86 *c) {
    uint32_t hdr = arg(c, 1), size = arg(c, 2);
    MidiOut &m = midi();
    if (arg(c, 0) != MIDI_HANDLE || !m.open) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }
    if (!hdr || size < MIDIHDR_SIZE || !gm_valid(hdr, MIDIHDR_SIZE)) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }
    uint32_t flags = rd32(hdr + MHDR_OFF_dwFlags);
    if (!(flags & MHDR_PREPARED)) {
        set_eax(c, MIDIERR_UNPREPARED);
        return;
    }

    uint32_t data = rd32(hdr + MHDR_OFF_lpData);
    uint32_t len = rd32(hdr + MHDR_OFF_dwBufferLength);
    if (len && (!data || !gm_valid(data, len))) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }
    if (len) {
        ++m.sysexes;
        host_midi_sysex(gm_ptr(data), len);
    }

    // Sent, so it is done and out of the queue before this returns. Windows
    // sets these before the MOM_DONE callback and the guest reads them to know
    // it may reuse the buffer.
    wr32(hdr + MHDR_OFF_dwFlags, (flags | MHDR_DONE) & ~MHDR_INQUEUE);
    if (m.callback) {
        // MOM_DONE is 0x3c9. Windows calls this from its own thread; here it
        // is called from the guest thread that sent the message, which is the
        // only thread allowed to re-enter translated code.
        guest_call(c, m.callback, MIDI_HANDLE, 0x3c9, m.instance, hdr);
    }
    set_eax(c, MMSYSERR_NOERROR);
}
// The mixer API: there is no mixer device.  Every call says so with
// MMSYSERR_NODRIVER, and the count of devices is zero, so a game leaves its
// volume sliders alone rather than driving a control that is not there.
void m_mixerGetNumDevs(X86 *c) {
    set_eax(c, 0);
}
// Failures for calls whose zero would be success: GDI_ERROR, E_NOTIMPL,
// DMLERR_SYS_ERROR, MMSYSERR_NOTSUPPORTED, MMIOERR_CHUNKNOTFOUND and -1.
void m_gdi_error(X86 *c) {
    set_eax(c, 0xffffffffu);
}
void m_e_notimpl(X86 *c) {
    set_eax(c, 0x80004001u);
}
void m_dde_refused(X86 *c) {
    set_eax(c, 0x400fu);
}
void m_mm_not_supported(X86 *c) {
    set_eax(c, 8);
}
void m_minus_one(X86 *c) {
    set_eax(c, 0xffffffffu);
}
void m_mixerNoDriver(X86 *c) {
    set_eax(c, 6); // MMSYSERR_NODRIVER
}

// VERSION.dll: the executable's own version resource, read out of the mapped
// image. A game that shows its version asks for its own module's
// VS_VERSIONINFO, and comctl32.dll the version the manifest binds; any
// other file has none here. GetFileVersionInfoA hands the
// block over as it is in the image (UTF-16 strings). VerQueryValue walks
// the root, translation table and string paths. ANSI queries use scratch
// space after the tree so a later wide query still sees the original data.
namespace {
struct VersionResource {
    uint32_t addr = 0; // guest address of the VS_VERSIONINFO block in the image
    uint32_t size = 0;
};

VersionResource find_version_resource() {
    VersionResource r;
    std::vector<ResourceName> names;
    if (!resource_names(16, &names) || names.empty())
        return r;
    const auto &name = names.front();
    uint32_t id = name.id, temp = 0;
    if (name.is_string) {
        uint32_t units = reg_units(name.name) + 1;
        temp = heap_alloc(units * 2);
        if (!temp)
            return r;
        gm_put_wstr(temp, name.name, units);
        id = temp;
    }
    uint32_t entry = resource_find(16, id);
    if (temp)
        heap_free(temp);
    if (entry)
        r.addr = resource_data(entry, &r.size);
    if (!r.addr)
        r.size = 0;
    return r;
}
// Reserve ANSI query scratch alongside the untouched UTF-16 resource. Both
// APIs return pointers within this caller-owned block, without a host cache.
uint32_t version_buffer_size(const VersionResource &r) {
    return ((r.size + 3) & ~3u) * 2;
}

// Whether `name` names the game's own executable: the same file however the
// caller spelled the directory.
bool names_own_executable(const std::string &name) {
    std::string leaf = name;
    size_t cut = leaf.find_last_of("\\/");
    if (cut != std::string::npos)
        leaf = leaf.substr(cut + 1);
    std::string exe = loader_exe_path();
    cut = exe.find_last_of("\\/");
    if (cut != std::string::npos)
        exe = exe.substr(cut + 1);
    if (exe.empty())
        exe = RECOMP_EXECUTABLE;
    return os_strcasecmp(leaf.c_str(), exe.c_str()) == 0;
}

// comctl32.dll's version is the one the executable's manifest binds: 6.10 when
// it depends on Microsoft.Windows.Common-Controls 6.0, else the 5.82 Windows
// loads for everything else. The VCL turns its themed painting on by this
// number, so the answer follows the manifest, not the host.
bool manifest_binds_common_controls_6() {
    std::vector<ResourceName> names;
    if (!resource_names(24, &names)) // RT_MANIFEST
        return false;
    const std::string assembly = "Microsoft.Windows.Common-Controls";
    for (const auto &name : names) {
        if (name.is_string)
            continue;
        uint32_t size = 0, entry = resource_find(24, name.id);
        uint32_t at = entry ? resource_data(entry, &size) : 0;
        if (!at || !size || !gm_valid(at, size))
            continue;
        const std::string text(reinterpret_cast<const char *>(g_mem + at), size);
        for (size_t hit = text.find(assembly); hit != std::string::npos;
             hit = text.find(assembly, hit + 1)) {
            size_t open = text.rfind('<', hit), close = text.find('>', hit);
            if (open != std::string::npos && close != std::string::npos &&
                text.substr(open, close - open).find("version=\"6.") != std::string::npos)
                return true;
        }
    }
    return false;
}

// A VS_VERSIONINFO holding only its VS_FIXEDFILEINFO, which is what a version
// check reads, in one block kept for the life of the process.
VersionResource comctl32_version_resource() {
    static uint32_t block = 0;
    if (!block)
        block = heap_alloc(92, true);
    if (!block)
        return VersionResource();
    const uint32_t file_ms = manifest_binds_common_controls_6() ? 0x0006000au : 0x00050052u;
    wr16(block, 92);     // wLength
    wr16(block + 2, 52); // wValueLength: sizeof(VS_FIXEDFILEINFO)
    wr16(block + 4, 0);  // wType: binary
    gm_put_wstr(block + 6, "VS_VERSION_INFO", 16);
    wr16(block + 38, 0); // padding to the value
    const uint32_t fixed[13] = {0xfeef04bdu, 0x00010000u, file_ms, 0x4a610456u, file_ms,
                                0x4a610456u, 0x3fu,       0,       0x00040004u, 2, // VFT_DLL
                                0,           0,           0};
    for (uint32_t i = 0; i < 13; ++i)
        wr32(block + 40 + 4 * i, fixed[i]);
    VersionResource r;
    r.addr = block;
    r.size = 92;
    return r;
}

// The version resource GetFileVersionInfo reads for `name`.
VersionResource version_resource_named(const std::string &name) {
    if (names_own_executable(name))
        return find_version_resource();
    size_t cut = name.find_last_of("\\/");
    const std::string leaf = cut == std::string::npos ? name : name.substr(cut + 1);
    if (os_strcasecmp(leaf.c_str(), "comctl32.dll") == 0)
        return comctl32_version_resource();
    return VersionResource();
}

// One block of a VS_VERSIONINFO tree, as it lies in guest memory.
struct VerBlock {
    uint32_t at = 0, length = 0, value_length = 0, type = 0;
    std::string key; // narrowed
    uint32_t value = 0, children = 0, end = 0;
};

bool read_block(uint32_t at, uint32_t limit, VerBlock *b) {
    if (at > limit || limit > GUEST_SIZE || !gm_valid(at, 6) || limit - at < 6)
        return false;
    b->at = at;
    b->length = rd16(at);
    b->value_length = rd16(at + 2);
    b->type = rd16(at + 4);
    if (b->length < 6 || at + b->length > limit)
        return false;
    b->end = at + b->length;
    uint32_t p = at + 6;
    bool terminated = false;
    b->key.clear();
    while (p + 2 <= b->end) {
        uint16_t w = rd16(p);
        p += 2;
        if (!w) {
            terminated = true;
            break;
        }
        b->key.push_back(w < 256 ? (char)w : '?');
    }
    if (!terminated)
        return false;
    p = (p + 3) & ~3u;
    b->value = p;
    uint32_t vbytes = b->type == 1 ? b->value_length * 2 : b->value_length;
    if (vbytes && (p > b->end || vbytes > b->end - p))
        return false;
    b->children = (p + vbytes + 3) & ~3u;
    return true;
}

bool find_child(const VerBlock &parent, const char *key, VerBlock *out) {
    for (uint32_t p = parent.children; p < parent.end;) {
        VerBlock c;
        if (!read_block(p, parent.end, &c))
            return false;
        if (os_strcasecmp(c.key.c_str(), key) == 0) {
            *out = c;
            return true;
        }
        p = (c.end + 3) & ~3u;
    }
    return false;
}

} // namespace

void version_size(X86 *c, const std::string &name) {
    uint32_t handle_out = arg(c, 1);
    if (handle_out && gm_valid(handle_out, 4))
        wr32(handle_out, 0);
    VersionResource r = version_resource_named(name);
    if (!r.size) {
        set_last_error(1813); // ERROR_RESOURCE_TYPE_NOT_FOUND
        set_eax(c, 0);
        return;
    }
    set_last_error(0);
    set_eax(c, version_buffer_size(r));
}

// GetFileVersionInfoA(name, handle, len, data)
void version_info(X86 *c, const std::string &name) {
    uint32_t len = arg(c, 2), data = arg(c, 3);
    VersionResource r = version_resource_named(name);
    if (!r.size) {
        set_last_error(1813);
        set_eax(c, 0);
        return;
    }
    if (!data || !gm_valid(data, len) || len < version_buffer_size(r)) {
        set_last_error(122); // ERROR_INSUFFICIENT_BUFFER
        set_eax(c, 0);
        return;
    }
    memcpy(g_mem + data, g_mem + r.addr, r.size);
    memset(g_mem + data + r.size, 0, version_buffer_size(r) - r.size);
    set_eax(c, 1);
}

// VerQueryValueA(block, subblock, ppBuffer, puLen)
void version_query(X86 *c, bool wide) {
    uint32_t block = arg(c, 0), sub = arg(c, 1), pbuf = arg(c, 2), plen = arg(c, 3);
    if (!block || !gm_valid(block, 6) || !sub || !pbuf || !gm_valid(pbuf, 4)) {
        set_eax(c, 0);
        return;
    }
    std::string path = wide ? gm_wstr(sub) : gm_str(sub);
    VerBlock root;
    if (!read_block(block, block + rd16(block), &root)) {
        set_eax(c, 0);
        return;
    }
    // Split on backslashes; a leading one names the root.
    std::vector<std::string> parts;
    std::string cur;
    for (char ch : path) {
        if (ch == '\\' || ch == '/') {
            if (!cur.empty())
                parts.push_back(cur);
            cur.clear();
        } else
            cur.push_back(ch);
    }
    if (!cur.empty())
        parts.push_back(cur);
    VerBlock b = root;
    for (const std::string &part : parts) {
        VerBlock child;
        if (!find_child(b, part.c_str(), &child)) {
            set_eax(c, 0);
            return;
        }
        b = child;
    }
    uint32_t out_len = b.value_length;
    if (parts.empty()) {
        // VS_FIXEDFILEINFO, whatever the header's own length says.
        out_len = b.value_length ? b.value_length : 0x34;
    } else if (b.type == 1 && !wide) {
        uint32_t ansi = block + ((root.length + 3) & ~3u) + (b.value - block) / 2;
        if (!gm_valid(ansi, b.value_length)) {
            set_eax(c, 0);
            return;
        }
        for (uint32_t i = 0; i < b.value_length; ++i) {
            uint16_t w = rd16(b.value + i * 2);
            wr8(ansi + i, uint8_t(w < 256 ? w : '?'));
        }
        b.value = ansi;
    }
    wr32(pbuf, b.value);
    if (plen && gm_valid(plen, 4))
        wr32(plen, out_len);
    set_eax(c, 1);
}

void v_GetFileVersionInfoSizeA(X86 *c) {
    version_size(c, gm_str(arg(c, 0)));
}
void v_GetFileVersionInfoSizeW(X86 *c) {
    version_size(c, gm_wstr(arg(c, 0)));
}
void v_GetFileVersionInfoA(X86 *c) {
    version_info(c, gm_str(arg(c, 0)));
}
void v_GetFileVersionInfoW(X86 *c) {
    version_info(c, gm_wstr(arg(c, 0)));
}
void v_VerQueryValueA(X86 *c) {
    version_query(c, false);
}
void v_VerQueryValueW(X86 *c) {
    version_query(c, true);
}

// mciGetErrorStringA(error, buffer, length): the one MCI answer given above.
void m_mciGetErrorStringA(X86 *c) {
    uint32_t buf = arg(c, 1), len = arg(c, 2);
    if (!buf || !len) {
        set_eax(c, 0);
        return;
    }
    gm_put_str(buf, "The specified device is not installed on the system.", len);
    set_eax(c, 1);
}

void m_mciSendCommandA(X86 *c) {
    log_once("mciSendCommandA", "mciSendCommandA(%08x): MCI is not implemented", arg(c, 1));
    set_eax(c, 266); // MCIERR_DEVICE_NOT_INSTALLED
}

} // namespace

// The bank's path, for a host that loads it before the guest starts. Inside
// midiOutOpen would be a guest thread holding the scheduler baton, and a
// SoundFont parse there stops every other guest thread for its duration.
std::string win32_midi_soundfont_path() {
    return midi_soundfont_path();
}

// ---------------------------------------------------------------------------
// The synth, when there is no host to provide one. Weak, so a host's own
// definitions win; a build without one accepts every message and plays
// nothing, which is what the shims above already report.
// ---------------------------------------------------------------------------
extern "C" {
__attribute__((weak)) int host_midi_open(const char *) {
    return 0;
}
__attribute__((weak)) void host_midi_short(uint32_t) {}
__attribute__((weak)) void host_midi_sysex(const void *, uint32_t) {}
__attribute__((weak)) void host_midi_reset(void) {}
__attribute__((weak)) void host_midi_close(void) {}
}

// More than one subsystem needs the once-a-frame seam, so this is a list and
// not a slot.
//
// It was a slot, and the audio shim held it, because audio was the first thing
// that needed a per-frame tick. The display then needed the same seam - this
// is the only place the guest's own message loop reaches once a frame - and
// the shape of the tree invited putting a display call inside the audio pump.
// That would have made the display's frame boundary a detail of qmixer.cpp,
// where nobody looking for it would find it, and would have made removing the
// audio pump silently remove the display's.
//
// Four is more than the subsystems that exist; registering more is a
// programming error rather than a condition to handle at runtime, so it says
// so and drops the extra rather than growing.
namespace {
const int kMaxFramePumps = 4;
void (*g_frame_pumps[kMaxFramePumps])(X86 *) = {nullptr, nullptr, nullptr, nullptr};
int g_frame_pump_count = 0;
} // namespace

void host_set_frame_pump(void (*fn)(X86 *c)) {
    if (!fn) {
        g_frame_pump_count = 0;
        return;
    } // clearing takes them all
    for (int i = 0; i < g_frame_pump_count; ++i)
        if (g_frame_pumps[i] == fn)
            return; // registering twice is once
    if (g_frame_pump_count >= kMaxFramePumps) {
        log_once("frame-pump-full",
                 "more than %d frame pumps registered; the last is dropped and "
                 "its subsystem will not tick",
                 kMaxFramePumps);
        return;
    }
    g_frame_pumps[g_frame_pump_count++] = fn;
}

void host_pump_timers(X86 *c) {
    // Before the timers, because a shim registered here may want to start a
    // sound that a timer callback then asks about.
    for (int i = 0; i < g_frame_pump_count; ++i)
        g_frame_pumps[i](c);

    if (g_mm_thread_mode) {
        if (!timers().empty())
            mm_ensure_worker();
        return;
    }
    mm_fire_due(c, false, 0);
}

namespace {
void mm_fire_due(X86 *c, bool worker, uint32_t generation) {
    if (timers().empty())
        return;
    uint32_t now = mm_clock();
    const uint32_t last_created = g_next_timer_id - 1;
    uint32_t after = 0;
    // Re-find by id after every callback: it may erase timers or recursively
    // pump them. Keep no allocation or iterator alive across guest code that
    // can ExitThread via longjmp. Newly created timers wait for the next pass.
    for (;;) {
        if (worker && g_mm_generation.load(std::memory_order_acquire) != generation)
            return;
        auto it = timers().upper_bound(after);
        while (it != timers().end() && it->first <= last_created &&
               (!it->second.alive || int32_t(now - it->second.next_due) < 0))
            ++it;
        if (it == timers().end() || it->first > last_created)
            break;
        MmTimer t = it->second;
        after = t.id;
        if (t.periodic) {
            // Keep the original phase, firing once after a stall and skipping
            // missed intervals. The default message-loop mode stays unchanged.
            it->second.next_due = worker
                                      ? t.next_due + ((now - t.next_due) / t.period + 1) * t.period
                                      : now + t.period;
        } else
            timers().erase(it);
        if (!t.callback)
            continue;
        if (t.event_mode) {
            if (!win32_signal_event(t.callback, t.event_pulse))
                log_once("timer-event-handle",
                         "timeSetEvent timer %u refers to handle %08x, which is not an event", t.id,
                         t.callback);
        } else {
            host_note_cadence("mm_callback");
            uint32_t args[5] = {t.id, 0, t.user, 0, 0};
            guest_call(c, t.callback, args, 5);
        }
    }
}

} // namespace

// A stable name for the virtual Windows account, independent of host identity.
// The size includes NUL on both success and the insufficient-buffer path.
static void a_GetUserNameA(X86 *c) {
    constexpr char name[] = "Player";
    uint32_t out = arg(c, 0), size = arg(c, 1);
    set_eax(c, 0);
    if (!size || !gm_valid(size, 4)) {
        set_last_error(87);
        return;
    }
    uint32_t capacity = rd32(size);
    wr32(size, sizeof name);
    if (capacity < sizeof name) {
        set_last_error(122);
        return;
    }
    if (!out || !gm_valid(out, sizeof name)) {
        set_last_error(87);
        return;
    }
    memcpy(g_mem + out, name, sizeof name);
    set_eax(c, 1);
}

// No AVIFile codec adapter is installed yet. Report missing codec support at
// open instead of inventing a successful file interface and corrupting the
// caller's stack. The game can follow its normal missing-video path.
static void avi_noop(X86 *c) {
    set_eax(c, 0);
}
static void avi_open_unsupported(X86 *c) {
    uint32_t out = arg(c, 0);
    if (out && gm_valid(out, 4))
        wr32(out, 0);
    set_eax(c, 0x80040154u); // REGDB_E_CLASSNOTREG
}
static void avi_bad_handle(X86 *c) {
    set_eax(c, 0x8004406cu);
}
static void avi_no_sample(X86 *c) {
    set_eax(c, 0xffffffffu);
}

// joyGetNumDevs: no joystick driver slots.
void m_joy_none(X86 *c) {
    set_eax(c, 0);
}

// The Audio Compression Manager, with no codecs installed: the driver list is
// empty and every conversion is refused, so a program falls back to the PCM
// it can play itself. Each takes its arguments off the stack as stdcall.
void m_acm_invalid_handle(X86 *c) {
    set_eax(c, 5); // MMSYSERR_INVALHANDLE
}
void m_acm_not_possible(X86 *c) {
    uint32_t has = arg(c, 0);
    if (has && gm_valid(has, 4))
        wr32(has, 0);
    set_eax(c, 512); // ACMERR_NOTPOSSIBLE
}
const ImportShim g_misc_shims[] = {
    // ADVAPI32
    {"ADVAPI32.dll", "GetUserNameA", 2, a_GetUserNameA},
    {"ADVAPI32.dll", "RegOpenKeyA", 3, a_RegOpenKeyA},
    {"ADVAPI32.dll", "RegOpenKeyExA", 5, a_RegOpenKeyExA},
    {"ADVAPI32.dll", "RegCreateKeyExA", 9, a_RegCreateKeyExA},
    {"ADVAPI32.dll", "RegCreateKeyA", 3, a_RegCreateKeyA},
    {"ADVAPI32.dll", "RegCloseKey", 1, a_RegCloseKey},
    {"ADVAPI32.dll", "RegQueryValueExA", 6, a_RegQueryValueExA},
    {"SHLWAPI.dll", "SHGetValueA", 6, s_SHGetValueA},
    {"SHLWAPI.dll", "SHSetValueA", 6, s_SHSetValueA},
    {"SHLWAPI.dll", "PathFileExistsA", 1, s_PathFileExistsA},
    {"SHLWAPI.dll", "PathRemoveArgsA", 1, s_PathRemoveArgsA},
    {"SHLWAPI.dll", "PathRemoveFileSpecA", 1, s_PathRemoveFileSpecA},
    {"SHLWAPI.dll", "PathUnquoteSpacesA", 1, s_PathUnquoteSpacesA},
    {"SHLWAPI.dll", "PathRemoveExtensionA", 1, s_PathRemoveExtensionA},
    {"KERNEL32.dll", "GetProcessVersion", 1, k_GetProcessVersion},
    {"ADVAPI32.dll", "RegSetValueExA", 6, a_RegSetValueExA},
    {"ADVAPI32.dll", "RegOpenKeyExW", 5, a_RegOpenKeyExW},
    {"ADVAPI32.dll", "RegCreateKeyExW", 9, a_RegCreateKeyExW},
    {"ADVAPI32.dll", "RegQueryValueExW", 6, a_RegQueryValueExW},
    {"ADVAPI32.dll", "RegSetValueExW", 6, a_RegSetValueExW},
    {"ADVAPI32.dll", "RegEnumKeyExW", 8, a_RegEnumKeyExW},
    {"ADVAPI32.dll", "RegEnumValueW", 8, a_RegEnumValueW},
    {"ADVAPI32.dll", "RegEnumKeyA", 4, a_RegEnumKeyA},
    {"ADVAPI32.dll", "RegEnumKeyExA", 8, a_RegEnumKeyExA},
    {"ADVAPI32.dll", "RegEnumValueA", 8, a_RegEnumValueA},
    {"ADVAPI32.dll", "RegQueryInfoKeyW", 12, a_RegQueryInfoKeyW},
    {"ADVAPI32.dll", "RegDeleteKeyW", 2, a_RegDeleteKeyW},
    {"ADVAPI32.dll", "RegDeleteValueW", 2, a_RegDeleteValueW},
    {"ADVAPI32.dll", "RegFlushKey", 1, a_RegFlushKey},
    {"ADVAPI32.dll", "RegConnectRegistryW", 3, a_RegDenied},
    {"ADVAPI32.dll", "RegLoadKeyW", 3, a_RegDenied},
    {"ADVAPI32.dll", "RegUnLoadKeyW", 2, a_RegDenied},
    {"ADVAPI32.dll", "RegSaveKeyW", 3, a_RegDenied},
    {"ADVAPI32.dll", "RegRestoreKeyW", 3, a_RegDenied},
    {"ADVAPI32.dll", "RegReplaceKeyW", 4, a_RegDenied},
    // GDI32
    {"GDI32.dll", "GetStockObject", 1, g_GetStockObject},
    // SHELL32
    {"SHELL32.dll", "ShellExecuteA", 6, s_ShellExecuteA},
    {"SHELL32.dll", "SHGetSpecialFolderPathA", 4, s_SHGetSpecialFolderPathA},
    {"SHFOLDER.dll", "SHGetFolderPathA", 5, s_SHGetFolderPathA},
    // ole32
    {"ole32.dll", "CoInitialize", 1, o_CoInitialize},
    {"ole32.dll", "OleInitialize", 1, o_CoInitialize},
    {"ole32.dll", "OleUninitialize", 0, o_CoUninitialize},
    {"ole32.dll", "CoInitializeEx", 2, o_CoInitialize},
    {"ole32.dll", "CoTaskMemAlloc", 1, o_CoTaskMemAlloc},
    {"ole32.dll", "CoTaskMemFree", 1, o_CoTaskMemFree},
    {"ole32.dll", "IsEqualGUID", 2, o_IsEqualGUID},
    {"ole32.dll", "CoUninitialize", 0, o_CoUninitialize},
    {"ole32.dll", "PropVariantClear", 1, o_PropVariantClear},
    {"ole32.dll", "PropVariantCopy", 2, o_PropVariantCopy},
    // IMM32
    {"IMM32.dll", "ImmGetContext", 1, i_ImmGetContext},
    {"IMM32.dll", "ImmReleaseContext", 2, i_ImmReleaseContext},
    {"IMM32.dll", "ImmGetOpenStatus", 1, i_ImmGetOpenStatus},
    {"IMM32.dll", "ImmSetOpenStatus", 2, i_ImmSetOpenStatus},
    {"IMM32.dll", "ImmGetCompositionStringA", 4, i_ImmGetCompositionStringA},
    {"IMM32.dll", "ImmGetCandidateListA", 4, i_ImmGetCandidateListA},
    {"IMM32.dll", "ImmSetCompositionWindow", 2, i_ImmSetCompositionWindow},
    // WSOCK32. D3DPopTB.exe imports these five by ordinal, so each shim is
    // registered under both the ordinal the IAT uses and the documented name
    // (which is what GetProcAddress would ask for).
    {"WSOCK32.dll", "WSAStartup", 2, w_WSAStartup},
    {"WSOCK32.dll", "ord115", 2, w_WSAStartup},
    {"WSOCK32.dll", "WSACleanup", 0, w_WSACleanup},
    {"WSOCK32.dll", "ord116", 0, w_WSACleanup},
    {"WSOCK32.dll", "gethostname", 2, w_gethostname},
    {"WSOCK32.dll", "ord57", 2, w_gethostname},
    {"WSOCK32.dll", "gethostbyname", 1, w_gethostbyname},
    {"WSOCK32.dll", "ord52", 1, w_gethostbyname},
    {"WSOCK32.dll", "inet_ntoa", 1, w_inet_ntoa},
    {"WSOCK32.dll", "ord11", 1, w_inet_ntoa},
    // WINMM: implemented
    {"WINMM.dll", "timeGetTime", 0, m_timeGetTime},
    {"WINMM.dll", "timeGetDevCaps", 2, m_timeGetDevCaps},
    {"_INMM.dll", "timeGetTime", 0, m_timeGetTime},
    {"_INMM.dll", "timeGetDevCaps", 2, m_timeGetDevCaps},
    {"_INMM.dll", "timeBeginPeriod", 1, m_timeBeginPeriod},
    {"_INMM.dll", "timeEndPeriod", 1, m_timeEndPeriod},
    {"WINMM.dll", "timeSetEvent", 5, m_timeSetEvent},
    {"WINMM.dll", "timeKillEvent", 1, m_timeKillEvent},
    {"WINMM.dll", "timeBeginPeriod", 1, m_timeBeginPeriod},
    {"WINMM.dll", "timeEndPeriod", 1, m_timeEndPeriod},
    {"WINMM.dll", "mmioOpenA", 3, m_mmioOpenA},
    {"WINMM.dll", "mmioRead", 3, m_mmioRead},
    {"WINMM.dll", "mmioSeek", 3, m_mmioSeek},
    {"WINMM.dll", "mmioClose", 2, m_mmioClose},
    {"WINMM.dll", "mmioSetBuffer", 4, m_mmioSetBuffer},
    // Not imported by this EXE, but mmio is only coherent with both halves.
    {"WINMM.dll", "mmioWrite", 3, m_mmioWrite},
    {"WINMM.dll", "mmioFlush", 2, m_mmioFlush},
    {"WINMM.dll", "midiOutGetNumDevs", 0, m_midiOutGetNumDevs},
    {"WINMM.dll", "auxGetNumDevs", 0, m_auxGetNumDevs},
    {"WINMM.dll", "midiOutGetDevCapsA", 3, m_midiOutGetDevCapsA},
    {"WINMM.dll", "midiOutOpen", 5, m_midiOutOpen},
    {"WINMM.dll", "midiOutClose", 1, m_midiOutClose},
    {"WINMM.dll", "midiOutReset", 1, m_midiOutReset},
    {"WINMM.dll", "midiOutShortMsg", 2, m_midiOutShortMsg},
    {"WINMM.dll", "midiOutLongMsg", 3, m_midiOutLongMsg},
    {"WINMM.dll", "midiOutPrepareHeader", 3, m_midiOutPrepareHeader},
    {"WINMM.dll", "midiOutUnprepareHeader", 3, m_midiOutUnprepareHeader},
    {"WINMM.dll", "mciSendCommandA", 4, m_mciSendCommandA},
    // _inmm exposes the same WinMM ABI. Until CD-file playback is modeled,
    // report the actual unavailable MCI device with its proper stack cleanup.
    {"_INMM.dll", "mciSendCommandA", 4, m_mciSendCommandA},
    {"WINMM.dll", "mciGetErrorStringA", 3, m_mciGetErrorStringA},
    {"WINMM.dll", "mixerGetNumDevs", 0, m_mixerGetNumDevs},
    {"WINMM.dll", "mixerOpen", 6, m_mixerNoDriver},
    {"WINMM.dll", "mixerClose", 1, m_mixerNoDriver},
    {"WINMM.dll", "mixerGetDevCapsA", 3, m_mixerNoDriver},
    {"WINMM.dll", "mixerGetLineInfoA", 3, m_mixerNoDriver},
    {"WINMM.dll", "mixerGetLineControlsA", 3, m_mixerNoDriver},
    {"WINMM.dll", "mixerGetControlDetailsA", 3, m_mixerNoDriver},
    {"WINMM.dll", "mixerSetControlDetails", 3, m_mixerNoDriver},
    {"VERSION.dll", "GetFileVersionInfoSizeA", 2, v_GetFileVersionInfoSizeA},
    {"VERSION.dll", "GetFileVersionInfoA", 4, v_GetFileVersionInfoA},
    {"VERSION.dll", "VerQueryValueA", 4, v_VerQueryValueA},
    {"VERSION.dll", "GetFileVersionInfoSizeW", 2, v_GetFileVersionInfoSizeW},
    {"VERSION.dll", "GetFileVersionInfoW", 4, v_GetFileVersionInfoW},
    {"VERSION.dll", "VerQueryValueW", 4, v_VerQueryValueW},
    // WINMM: logging-only, correct stdcall pop counts so the guest stack stays
    // balanced. MIDI and aux output belong to the audio task.
    {"WINMM.dll", "auxGetDevCapsA", 3, nullptr},
    {"WINMM.dll", "auxGetVolume", 2, nullptr},
    {"WINMM.dll", "auxSetVolume", 2, nullptr},
    // Text: ANSI_CHARSET (0) and no special language processing (0).
    {"GDI32.dll", "GetTextCharset", 1, nullptr},
    {"GDI32.dll", "GetFontLanguageInfo", 1, nullptr},
    // The rest of what Director's Xtras import. Security descriptors, DDE,
    // carets, printers, metafiles, OLE drag and drop and the Windows 9x
    // 16-bit thunks (KERNEL32 ordinals 35-37) are not modelled. Where zero
    // would read as success, the entry answers the call's own failure.
    {"ADVAPI32.dll", "AccessCheck", 8, nullptr},
    {"ADVAPI32.dll", "AddAccessAllowedAce", 4, nullptr},
    {"ADVAPI32.dll", "AllocateAndInitializeSid", 11, nullptr},
    {"ADVAPI32.dll", "FreeSid", 1, nullptr},
    {"ADVAPI32.dll", "GetLengthSid", 1, nullptr},
    {"ADVAPI32.dll", "ImpersonateSelf", 1, nullptr},
    {"ADVAPI32.dll", "InitializeAcl", 3, nullptr},
    {"ADVAPI32.dll", "InitializeSecurityDescriptor", 2, nullptr},
    {"ADVAPI32.dll", "IsValidSecurityDescriptor", 1, nullptr},
    {"ADVAPI32.dll", "OpenThreadToken", 4, nullptr},
    {"ADVAPI32.dll", "RevertToSelf", 0, nullptr},
    {"ADVAPI32.dll", "SetSecurityDescriptorDacl", 4, nullptr},
    {"ADVAPI32.dll", "SetSecurityDescriptorGroup", 3, nullptr},
    {"ADVAPI32.dll", "SetSecurityDescriptorOwner", 3, nullptr},
    {"GDI32.dll", "CloseMetaFile", 1, nullptr},
    {"GDI32.dll", "CopyMetaFileA", 2, nullptr},
    {"GDI32.dll", "CreateMetaFileA", 1, nullptr},
    {"GDI32.dll", "DeleteMetaFile", 1, nullptr},
    {"GDI32.dll", "EnumMetaFile", 4, nullptr},
    {"GDI32.dll", "GetMetaFileBitsEx", 3, nullptr},
    {"GDI32.dll", "PlayMetaFile", 2, nullptr},
    {"GDI32.dll", "PlayMetaFileRecord", 4, nullptr},
    {"GDI32.dll", "SetMetaFileBitsEx", 2, nullptr},
    {"GDI32.dll", "CreateScalableFontResourceA", 4, nullptr},
    {"GDI32.dll", "GetOutlineTextMetricsA", 3, nullptr},
    {"GDI32.dll", "GetGlyphOutlineA", 7, m_gdi_error},
    {"GDI32.dll", "GetGlyphOutlineW", 7, m_gdi_error},
    {"KERNEL32.dll", "DosDateTimeToFileTime", 3, nullptr},
    {"KERNEL32.dll", "GetPrivateProfileSectionA", 4, nullptr},
    {"KERNEL32.dll", "WritePrivateProfileSectionA", 3, nullptr},
    {"KERNEL32.dll", "WriteProfileStringA", 3, nullptr},
    {"KERNEL32.dll", "GetThreadSelectorEntry", 3, nullptr},
    {"KERNEL32.dll", "MoveFileExA", 3, nullptr},
    {"KERNEL32.dll", "ReadProcessMemory", 5, nullptr},
    {"USER32.dll", "GetQueueStatus", 1, nullptr}, // nothing new in the queue
    {"ole32.dll", "CoFreeUnusedLibraries", 0, nullptr},
    {"KERNEL32.dll", "ord35", 1, nullptr},
    {"KERNEL32.dll", "ord36", 1, nullptr},
    {"KERNEL32.dll", "ord37", 2, nullptr},
    {"SHELL32.dll", "FindExecutableA", 3, nullptr},
    {"USER32.dll", "CheckDlgButton", 3, nullptr},
    {"USER32.dll", "CheckRadioButton", 4, nullptr},
    {"USER32.dll", "CreateCaret", 4, nullptr},
    {"USER32.dll", "DestroyCaret", 0, nullptr},
    {"USER32.dll", "SetCaretPos", 2, nullptr},
    {"USER32.dll", "GetCaretBlinkTime", 0, nullptr},
    {"USER32.dll", "ScrollDC", 7, nullptr},
    {"USER32.dll", "DdeInitializeA", 4, m_dde_refused},
    {"USER32.dll", "DdeUninitialize", 1, nullptr},
    {"USER32.dll", "DdeConnect", 4, nullptr},
    {"USER32.dll", "DdeDisconnect", 1, nullptr},
    {"USER32.dll", "DdeClientTransaction", 8, nullptr},
    {"USER32.dll", "DdeCreateStringHandleA", 3, nullptr},
    {"USER32.dll", "DdeFreeStringHandle", 2, nullptr},
    {"USER32.dll", "DdeQueryConvInfo", 3, nullptr},
    {"WINMM.dll", "midiOutGetVolume", 2, m_mm_not_supported},
    {"WINMM.dll", "midiOutSetVolume", 2, m_mm_not_supported},
    {"WINMM.dll", "mmioDescend", 4, m_mmioDescend},
    {"WINMM.dll", "mmioAscend", 3, m_mmioAscend},
    {"WINMM.dll", "mmioGetInfo", 3, m_mmioGetInfo},
    {"WINMM.dll", "mmioSetInfo", 3, m_mmioSetInfo},
    {"WINMM.dll", "mmioAdvance", 3, m_mmioAdvance},
    {"WINSPOOL.DRV", "DeviceCapabilitiesA", 5, m_minus_one},
    {"WINSPOOL.DRV", "EnumJobsA", 8, nullptr},
    {"WINSPOOL.DRV", "GetPrinterA", 5, nullptr},
    {"WINSPOOL.DRV", "SetPrinterA", 4, nullptr},
    {"comdlg32.dll", "PageSetupDlgA", 1, nullptr},
    {"ole32.dll", "CoGetMalloc", 2, m_e_notimpl},
    {"ole32.dll", "CoLockObjectExternal", 3, m_e_notimpl},
    {"ole32.dll", "CoRegisterClassObject", 5, m_e_notimpl},
    {"ole32.dll", "CoRevokeClassObject", 1, m_e_notimpl},
    {"ole32.dll", "DoDragDrop", 4, m_e_notimpl},
    {"ole32.dll", "OleGetClipboard", 1, m_e_notimpl},
    {"ole32.dll", "OleSetClipboard", 1, m_e_notimpl},
    {"ole32.dll", "RegisterDragDrop", 2, m_e_notimpl},
    {"ole32.dll", "RevokeDragDrop", 1, m_e_notimpl},
    {"ole32.dll", "ReleaseStgMedium", 1, nullptr},
    {"ole32.dll", "StringFromGUID2", 3, nullptr},
    // DirectX and third-party DLLs are owned by later tasks; these entries only
    // record the callee's pop count so an early call cannot unbalance the stack.
    // Direct3D 9, D3DX 9 and DirectInput 8: a shader-era game's graphics and
    // input DLLs. The kit models neither yet, so these record the callee's
    // stdcall pop count and nothing else. Without a count the runtime cannot
    // balance the stack after the call, and a game that calls a few of them
    // during start-up returns into rubbish.
    {"d3d9.dll", "Direct3DCreate9", 1, nullptr},
    {"d3dx9_26.dll", "D3DXCreateEffectPool", 1, nullptr},
    {"d3dx9_26.dll", "D3DXCreateEffectFromResourceA", 9, nullptr},
    {"d3dx9_26.dll", "D3DXMatrixMultiply", 3, nullptr},
    {"d3dx9_26.dll", "D3DXMatrixInverse", 3, nullptr},
    {"d3dx9_26.dll", "D3DXMatrixTranspose", 2, nullptr},
    {"d3dx9_26.dll", "D3DXMatrixOrthoLH", 5, nullptr},
    {"d3dx9_26.dll", "D3DXMatrixPerspectiveLH", 5, nullptr},
    {"d3dx9_26.dll", "D3DXMatrixTranslation", 4, nullptr},
    {"d3dx9_26.dll", "D3DXVec4Transform", 3, nullptr},
    {"d3dx9_26.dll", "D3DXVec3Transform", 3, nullptr},
    {"d3dx9_26.dll", "D3DXVec3TransformNormal", 3, nullptr},
    {"d3dx9_26.dll", "D3DXVec3TransformCoordArray", 6, nullptr},
    {"d3dx9_26.dll", "D3DXVec3Normalize", 2, nullptr},
    {"DINPUT8.dll", "DirectInput8Create", 5, nullptr},
    {"SHFOLDER.dll", "SHGetFolderPathA", 5, s_SHGetFolderPathA},
    {"DSOUND.dll", "ord6", 3, nullptr}, // DirectSoundCaptureCreate
    {"USER32.dll", "keybd_event", 4, m_keybd_event},
    // DPLAYX by ordinal (1 DirectPlayCreate, 2 DirectPlayEnumerateA) and by name.
    {"DPLAYX.dll", "ord1", 3, m_DirectPlayCreate},
    {"DPLAYX.dll", "DirectPlayCreate", 3, m_DirectPlayCreate},
    {"DPLAYX.dll", "ord2", 2, m_DirectPlayEnumerateA},
    {"DPLAYX.dll", "DirectPlayEnumerateA", 2, m_DirectPlayEnumerateA},
    // 4 DirectPlayLobbyCreateA(guid, out, outer, data, size): no lobby either.
    {"DPLAYX.dll", "ord4", 5, m_DirectPlayCreate},
    {"DPLAYX.dll", "DirectPlayLobbyCreateA", 5, m_DirectPlayCreate},
    {"WINMM.dll", "joyGetDevCapsA", 3, m_joy_unplugged},
    {"WINMM.dll", "joyGetPosEx", 2, m_joy_unplugged},
    {"WINMM.dll", "joyGetPos", 2, m_joy_unplugged},
    {"WINMM.dll", "joyGetNumDevs", 0, m_joy_none},
    {"WINMM.dll", "mciGetDeviceIDA", 1, nullptr},
    // MSACM32: no codecs (m_acm_not_possible). acmDriverEnum lists nothing.
    {"MSACM32.dll", "acmDriverEnum", 3, nullptr},
    {"MSACM32.dll", "acmDriverDetailsA", 3, m_acm_invalid_handle},
    {"MSACM32.dll", "acmDriverPriority", 3, nullptr},
    {"MSACM32.dll", "acmStreamOpen", 8, m_acm_not_possible},
    {"MSACM32.dll", "acmStreamSize", 4, m_acm_invalid_handle},
    {"MSACM32.dll", "acmStreamPrepareHeader", 3, m_acm_invalid_handle},
    {"MSACM32.dll", "acmStreamUnprepareHeader", 3, m_acm_invalid_handle},
    {"MSACM32.dll", "acmStreamConvert", 3, m_acm_invalid_handle},
    {"MSACM32.dll", "acmStreamClose", 2, m_acm_invalid_handle},
    {"KERNEL32.dll", "WinExec", 2, m_WinExec},
    {"KERNEL32.dll", "CreateProcessA", 10, m_CreateProcessA},
    {"KERNEL32.dll", "GetExitCodeProcess", 2, m_GetExitCodeProcess},
    // Coktel Vision's LoadServ.dll, the network client its educational titles
    // ship, here with no network. Init reports failure and DLL_NEW makes no
    // client, so the game keeps its Internet screens closed. Init/DLL_NEW/DLL_DELETE are
    // cdecl; the CWinetCltTcp methods are thiscall.
    {"LoadServ.dll", "InitWinet", ARGC_CDECL, nullptr},
    {"LoadServ.dll", "InitSystem421", ARGC_CDECL, nullptr},
    {"LoadServ.dll", "ReleaseWinet", 0, nullptr},
    {"LoadServ.dll", "ReleaseSystem421", 0, nullptr},
    {"LoadServ.dll", "?DLL_NEW@CWinetCltTcp@@SAPAV1@HPBDPAXH@Z", ARGC_CDECL, nullptr},
    {"LoadServ.dll", "?DLL_DELETE@CWinetCltTcp@@SAXPAV1@@Z", ARGC_CDECL, nullptr},
    {"LoadServ.dll", "?Send@CWinetCltTcp@@QAEJPAUSProtocolClient@@@Z", 1, nullptr},
    {"LoadServ.dll", "?Close@CWinetCltTcp@@QAEJXZ", 0, nullptr},
    {"LoadServ.dll", "?Connection@CWinetCltTcp@@QAEJPBDGJJ@Z", 4, nullptr},
    {"LoadServ.dll", "?Run@CWinetCltTcp@@QAEJXZ", 0, nullptr},
    // Wave in and out: the audio task owns the behaviour; these keep the
    // stack balanced until it lands.
    {"WINMM.dll", "waveOutGetNumDevs", 0, nullptr},
    {"WINMM.dll", "waveOutGetDevCapsA", 3, nullptr},
    {"WINMM.dll", "waveOutOpen", 6, nullptr},
    {"WINMM.dll", "waveOutClose", 1, nullptr},
    {"WINMM.dll", "waveOutPrepareHeader", 3, nullptr},
    {"WINMM.dll", "waveOutUnprepareHeader", 3, nullptr},
    {"WINMM.dll", "waveOutWrite", 3, nullptr},
    {"WINMM.dll", "waveOutReset", 1, nullptr},
    {"WINMM.dll", "waveOutGetPosition", 3, nullptr},
    {"WINMM.dll", "waveOutSetVolume", 2, nullptr},
    {"WINMM.dll", "waveInGetNumDevs", 0, nullptr},
    {"WINMM.dll", "waveInGetDevCapsA", 3, nullptr},
    {"WINMM.dll", "waveInOpen", 6, nullptr},
    {"WINMM.dll", "waveInClose", 1, nullptr},
    {"WINMM.dll", "waveInPrepareHeader", 3, nullptr},
    {"WINMM.dll", "waveInUnprepareHeader", 3, nullptr},
    {"WINMM.dll", "waveInAddBuffer", 3, nullptr},
    {"WINMM.dll", "waveInStart", 1, nullptr},
    {"WINMM.dll", "waveInStop", 1, nullptr},
    {"WINMM.dll", "waveInReset", 1, nullptr},
    {"WINMM.dll", "waveInGetPosition", 3, nullptr},
    // Winsock 2: present, with the network down (see s_socket_error). Like
    // WSOCK32 above, each export is listed under its name and, where speed.exe
    // imports it that way, under the WS2_32 ordinal its IAT uses.
    {"WS2_32.dll", "WSAStartup", 2, w_WSAStartup},
    {"WS2_32.dll", "ord115", 2, w_WSAStartup},
    {"WS2_32.dll", "WSACleanup", 0, w_WSACleanup},
    {"WS2_32.dll", "ord116", 0, w_WSACleanup},
    {"WS2_32.dll", "WSAGetLastError", 0, s_WSAGetLastError},
    {"WS2_32.dll", "ord111", 0, s_WSAGetLastError},
    {"WS2_32.dll", "WSAIoctl", 9, s_socket_error},
    {"WS2_32.dll", "WSACreateEvent", 0, s_false},
    {"WS2_32.dll", "WSACloseEvent", 1, s_false},
    {"WS2_32.dll", "WSASetEvent", 1, s_false},
    {"WS2_32.dll", "WSAResetEvent", 1, s_false},
    {"WS2_32.dll", "WSAWaitForMultipleEvents", 5, s_WSAWaitForMultipleEvents},
    {"WS2_32.dll", "WSARecv", 7, s_socket_error},
    {"WS2_32.dll", "WSARecvFrom", 9, s_socket_error},
    {"WS2_32.dll", "WSAGetOverlappedResult", 5, s_false},
    {"WS2_32.dll", "socket", 3, s_socket_down},
    {"WS2_32.dll", "ord23", 3, s_socket_down},
    {"WS2_32.dll", "bind", 3, s_socket_error},
    {"WS2_32.dll", "ord2", 3, s_socket_error},
    {"WS2_32.dll", "connect", 3, s_socket_error},
    {"WS2_32.dll", "ord4", 3, s_socket_error},
    {"WS2_32.dll", "listen", 2, s_socket_error},
    {"WS2_32.dll", "ord13", 2, s_socket_error},
    {"WS2_32.dll", "accept", 3, s_socket_down},
    {"WS2_32.dll", "ord1", 3, s_socket_down},
    {"WS2_32.dll", "send", 4, s_socket_error},
    {"WS2_32.dll", "ord19", 4, s_socket_error},
    {"WS2_32.dll", "recv", 4, s_socket_error},
    {"WS2_32.dll", "ord16", 4, s_socket_error},
    {"WS2_32.dll", "sendto", 6, s_socket_error},
    {"WS2_32.dll", "ord20", 6, s_socket_error},
    {"WS2_32.dll", "recvfrom", 6, s_socket_error},
    {"WS2_32.dll", "ord17", 6, s_socket_error},
    {"WS2_32.dll", "select", 5, s_socket_error},
    {"WS2_32.dll", "ord18", 5, s_socket_error},
    {"WS2_32.dll", "shutdown", 2, s_socket_error},
    {"WS2_32.dll", "ord22", 2, s_socket_error},
    {"WS2_32.dll", "closesocket", 1, s_socket_error},
    {"WS2_32.dll", "ord3", 1, s_socket_error},
    {"WS2_32.dll", "ioctlsocket", 3, s_socket_error},
    {"WS2_32.dll", "ord10", 3, s_socket_error},
    {"WS2_32.dll", "getsockopt", 5, s_socket_error},
    {"WS2_32.dll", "ord7", 5, s_socket_error},
    {"WS2_32.dll", "setsockopt", 5, s_socket_error},
    {"WS2_32.dll", "ord21", 5, s_socket_error},
    {"WS2_32.dll", "getpeername", 3, s_socket_error},
    {"WS2_32.dll", "ord5", 3, s_socket_error},
    {"WS2_32.dll", "getsockname", 3, s_socket_error},
    {"WS2_32.dll", "ord6", 3, s_socket_error},
    {"WS2_32.dll", "gethostbyname", 1, s_gethostbyname},
    {"WS2_32.dll", "ord52", 1, s_gethostbyname},
    {"WS2_32.dll", "gethostname", 2, w_gethostname},
    {"WS2_32.dll", "ord57", 2, w_gethostname},
    {"NETAPI32.dll", "Netbios", 1, s_Netbios},
    {"DDRAW.dll", "DirectDrawCreate", 3, nullptr},
    {"DDRAW.dll", "DirectDrawEnumerateA", 2, nullptr},
    {"DINPUT.dll", "DirectInputCreateA", 4, nullptr},
    {"DSOUND.dll", "ord1", 3, nullptr}, // DirectSoundCreate

    // QMIXER and weanetr: the audio and network tasks own the behaviour, but a
    // callee-cleanup DLL must pop its arguments or the guest stack drifts. The
    // counts below are recovered, not guessed: each one is the `ret n` the
    // export actually executes in original/gog/QMixer.dll and
    // original/gog/WEANETR.dll, reached by a fall-through walk from the export
    // address. For weanetr every count independently matches the MSVC name
    // mangling (`QAE` = __thiscall, `this` in ECX, the rest on the stack), so
    // the two derivations agree on all 17 methods.
    {"QMIXER.dll", "QSWaveMixSetSpeakerPlacement", 2, nullptr},
    {"QMIXER.dll", "QSWaveMixSetSpeedOfSound", 3, nullptr},
    {"QMIXER.dll", "QSWaveMixSetPanRate", 4, nullptr},
    {"QMIXER.dll", "QSWaveMixSetListenerOrientation", 4, nullptr},
    {"QMIXER.dll", "QSWaveMixSetListenerPosition", 3, nullptr},
    {"QMIXER.dll", "QSWaveMixSetVolume", 4, nullptr},
    {"QMIXER.dll", "QSWaveMixSetDistanceMapping", 4, nullptr},
    {"QMIXER.dll", "QSWaveMixSetSourceCone", 6, nullptr},
    {"QMIXER.dll", "QSWaveMixSetFrequency", 4, nullptr},
    {"QMIXER.dll", "QSWaveMixSetListenerVelocity", 3, nullptr},
    {"QMIXER.dll", "QSWaveMixSetSourceVelocity", 4, nullptr},
    {"QMIXER.dll", "QSWaveMixSetSourcePosition", 4, nullptr},
    {"QMIXER.dll", "QSWaveMixSetPosition", 4, nullptr},
    {"QMIXER.dll", "QSWaveMixRestartChannel", 3, nullptr},
    {"QMIXER.dll", "QSWaveMixPauseChannel", 3, nullptr},
    {"QMIXER.dll", "QSWaveMixStopChannel", 3, nullptr},
    {"QMIXER.dll", "QSWaveMixConfigureChannel", 5, nullptr},
    {"QMIXER.dll", "QSWaveMixEnableChannel", 4, nullptr},
    {"QMIXER.dll", "QSWaveMixOpenWaveEx", 3, nullptr},
    {"QMIXER.dll", "QSWaveMixFreeWave", 2, nullptr},
    {"QMIXER.dll", "QSWaveMixPlayEx", 6, nullptr},
    {"AVIFIL32.dll", "AVIFileInit", 0, avi_noop},
    {"AVIFIL32.dll", "AVIFileExit", 0, avi_noop},
    {"AVIFIL32.dll", "AVIFileOpenA", 4, avi_open_unsupported},
    {"AVIFIL32.dll", "AVIFileGetStream", 4, avi_bad_handle},
    {"AVIFIL32.dll", "AVIFileRelease", 1, avi_noop},
    {"AVIFIL32.dll", "AVIStreamRelease", 1, avi_noop},
    {"AVIFIL32.dll", "AVIStreamInfoA", 3, avi_bad_handle},
    {"AVIFIL32.dll", "AVIStreamReadFormat", 4, avi_bad_handle},
    {"AVIFIL32.dll", "AVIStreamRead", 7, avi_bad_handle},
    {"AVIFIL32.dll", "AVIStreamBeginStreaming", 4, avi_bad_handle},
    {"AVIFIL32.dll", "AVIStreamEndStreaming", 1, avi_bad_handle},
    {"AVIFIL32.dll", "AVIStreamFindSample", 3, avi_no_sample},
    {"AVIFIL32.dll", "AVIStreamSampleToTime", 2, avi_no_sample},
    {"AVIFIL32.dll", "AVIStreamTimeToSample", 2, avi_no_sample},
    {"QMIXER.dll", "QSWaveMixCloseSession", 1, nullptr},
    {"QMIXER.dll", "QSWaveMixGetDirectSound", 2, nullptr},
    {"QMIXER.dll", "QSWaveMixInitEx", 1, nullptr},
    {"QMIXER.dll", "QSWaveMixActivate", 2, nullptr},
    {"QMIXER.dll", "QSWaveMixOpenChannel", 3, nullptr},
    {"QMIXER.dll", "QSWaveMixSetOptions", 3, nullptr},
    {"QMIXER.dll", "QSWaveMixPump", 0, nullptr},
    {"weanetr.dll", "?SendData@MLDPlay@@QAEHKPAXKKPAK@Z", 5, nullptr},
    {"weanetr.dll", "?GetPlayerInfo@MLDPlay@@QAEHPAUMLDPLAY_PLAYERINFO@@@Z", 1, nullptr},
    {"weanetr.dll", "?EnumerateServices@MLDPlay@@QAEHP6GXPAXPAGPAU_GUID@@K0@Z0@Z", 2, nullptr},
    {"weanetr.dll",
     "?AreWeLobbied@MLDPlay@@QAEKP6GXKPAXKK0@ZPAU_GUID@@PAUMLDPLAY_LOBBYINFO@@PAKPAG5KK@Z", 8,
     nullptr},
    {"weanetr.dll", "?StartupNetwork@MLDPlay@@QAEHP6GXKPAXKK0@Z@Z", 1, nullptr},
    {"weanetr.dll", "?ShutdownNetwork@MLDPlay@@QAEHXZ", 0, nullptr},
    {"weanetr.dll", "?SendMSResults@MLDPlay@@QAEKPAD@Z", 1, nullptr},
    {"weanetr.dll", "?EnumerateNetworkMediums@MLDPlay@@QAEKP6GXPAGPAX@Z1@Z", 2, nullptr},
    {"weanetr.dll", "?GetCurrentMs@MLDPlay@@QAEKXZ", 0, nullptr},
    {"weanetr.dll", "?CreateSession@MLDPlay@@QAEHPAKPAG1PAXK@Z", 5, nullptr},
    {"weanetr.dll", "?EnumerateSessions@MLDPlay@@QAEHKP6GXPAUMLDPLAY_SESSIONDESC@@PAX@ZK1@Z", 4,
     nullptr},
    {"weanetr.dll", "?JoinSession@MLDPlay@@QAEHPAUMLDPLAY_SESSIONDESC@@PAKPAGPAX@Z", 4, nullptr},
    {"weanetr.dll", "?CreateNetworkAddress@MLDPlay@@QAEHPAXK0PAK@Z", 4, nullptr},
    {"weanetr.dll", "?EnableNewPlayers@MLDPlay@@QAEXH@Z", 1, nullptr},
    {"weanetr.dll", "?DestroySession@MLDPlay@@QAEHXZ", 0, nullptr},
    {"weanetr.dll", "?SetupConnection@MLDPlay@@QAEHPAXPAU_GUID@@0@Z", 3, nullptr},
    {"weanetr.dll", "?SendChat@MLDPlay@@QAEHKPAGKPAK@Z", 4, nullptr},
};
const size_t g_misc_shim_count = sizeof(g_misc_shims) / sizeof(g_misc_shims[0]);

// Baton-free versions (imports.h ImportFreeShim): a clock read with no side effect.
const ImportFreeShim g_misc_free_shims[] = {
    {"WINMM.dll", "timeGetTime", mf_timeGetTime},
    {"_INMM.dll", "timeGetTime", mf_timeGetTime},
};
const size_t g_misc_free_shim_count = sizeof(g_misc_free_shims) / sizeof(g_misc_free_shims[0]);
