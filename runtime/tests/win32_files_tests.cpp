// kernel32 and advapi32 calls that need files but no game: temporary file
// names, WIN.INI defaults and ANSI registry enumeration, through the same
// import shims a guest calls. Paths resolve inside a scratch directory.
#include "../imports.h"
#include "../loader.h"
#include "../memory.h"
#include "../win32.h"
#include "../../platform/os.h"
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <string>

static int checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            ++failures;                                                                            \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x);                                        \
        }                                                                                          \
    } while (0)
static std::string g_root;
static int resolver(const char *relative, int op, char *out, size_t cap) {
    std::string path = g_root + "/" + relative;
    OsStat st{};
    if (op == WIN32_FILE_READ && os_stat(path.c_str(), &st) != 0)
        return 0;
    if (path.size() + 1 > cap)
        return 0;
    memcpy(out, path.c_str(), path.size() + 1);
    return 1;
}
static uint32_t call(X86 *c, const char *dll, const char *name,
                     std::initializer_list<uint32_t> args = {}) {
    return guest_call(c, imports_resolve(dll, name), args.begin(), int(args.size()));
}

int main() {
    std::string root = std::string(os_temp_dir()) + "/recomp-win32-files-XXXXXX";
    if (os_mkdtemp(root.data()) != 0)
        return 1;
    g_root = root;
    mem_init();
    imports_init();
    win32_init(".");
    win32_set_file_ops(resolver, nullptr);
    X86 *c = loader_context();
    loader_init_context(c);
    const uint32_t s = heap_alloc(0x1000, true);

    // GetTempFileNameA: unique 0 picks a free number and creates the file.
    gm_put_str(s, ".", 8);
    gm_put_str(s + 0x10, "fontxtra", 16);
    const uint32_t first = call(c, "kernel32.dll", "GetTempFileNameA", {s, s + 0x10, 0, s + 0x100});
    const std::string name = gm_str(s + 0x100);
    CHECK(first != 0);
    CHECK(name.size() > 8 && name.compare(name.size() - 4, 4, ".TMP") == 0);
    CHECK(name.find("\\fon") != std::string::npos);
    CHECK(call(c, "kernel32.dll", "GetFileAttributesA", {s + 0x100}) != 0xffffffffu);
    const uint32_t second =
        call(c, "kernel32.dll", "GetTempFileNameA", {s, s + 0x10, 0, s + 0x200});
    CHECK(second != 0 && second != first && gm_str(s + 0x200) != name);
    // A given number only names the file.
    CHECK(call(c, "kernel32.dll", "GetTempFileNameA", {s, s + 0x10, 0x1f, s + 0x300}) == 0x1f);
    CHECK(gm_str(s + 0x300).size() > 9 &&
          gm_str(s + 0x300).compare(gm_str(s + 0x300).size() - 9, 9, "fon1F.TMP") == 0);
    CHECK(call(c, "kernel32.dll", "GetFileAttributesA", {s + 0x300}) == 0xffffffffu);

    // WIN.INI: there is none, so every lookup gives its default.
    gm_put_str(s + 0x400, "windows", 16);
    gm_put_str(s + 0x410, "device", 16);
    gm_put_str(s + 0x420, " fallback ", 16);
    CHECK(call(c, "kernel32.dll", "GetProfileIntA", {s + 0x400, s + 0x410, 500}) == 500);
    wr32(s + 0x505, 0xa5a5a5a5);
    CHECK(call(c, "kernel32.dll", "GetProfileStringA",
               {s + 0x400, s + 0x410, s + 0x420, s + 0x500, 5}) == 4);
    CHECK(gm_str(s + 0x500) == "fall" && rd32(s + 0x505) == 0xa5a5a5a5);

    // ANSI registry enumeration: two subkeys, one value.
    gm_put_str(s + 0x600, "Software\\Recomp\\Enum", 64);
    CHECK(call(c, "advapi32.dll", "RegCreateKeyA", {0x80000001u, s + 0x600, s + 0x640}) == 0);
    const uint32_t key = rd32(s + 0x640);
    gm_put_str(s + 0x650, "Beta", 16);
    gm_put_str(s + 0x660, "Alpha", 16);
    CHECK(call(c, "advapi32.dll", "RegCreateKeyA", {key, s + 0x650, s + 0x644}) == 0);
    CHECK(call(c, "advapi32.dll", "RegCreateKeyA", {key, s + 0x660, s + 0x648}) == 0);
    gm_put_str(s + 0x670, "Path", 16);
    gm_put_str(s + 0x680, "D:\\", 16);
    CHECK(call(c, "advapi32.dll", "RegSetValueExA", {key, s + 0x670, 0, 1, s + 0x680, 4}) == 0);
    CHECK(call(c, "advapi32.dll", "RegEnumKeyA", {key, 0, s + 0x700, 32}) == 0);
    CHECK(gm_str(s + 0x700) == "Alpha");
    CHECK(call(c, "advapi32.dll", "RegEnumKeyA", {key, 1, s + 0x700, 4}) == 234); // too small
    wr32(s + 0x740, 32);
    CHECK(call(c, "advapi32.dll", "RegEnumKeyExA", {key, 1, s + 0x700, s + 0x740, 0, 0, 0, 0}) ==
          0);
    CHECK(gm_str(s + 0x700) == "Beta" && rd32(s + 0x740) == 4);
    CHECK(call(c, "advapi32.dll", "RegEnumKeyA", {key, 2, s + 0x700, 32}) == 259);
    wr32(s + 0x740, 32);
    wr32(s + 0x744, 16);
    CHECK(call(c, "advapi32.dll", "RegEnumValueA",
               {key, 0, s + 0x700, s + 0x740, 0, s + 0x748, s + 0x760, s + 0x744}) == 0);
    CHECK(gm_str(s + 0x700) == "Path" && rd32(s + 0x748) == 1 && gm_str(s + 0x760) == "D:\\");
    wr32(s + 0x740, 32);
    CHECK(call(c, "advapi32.dll", "RegEnumValueA", {key, 1, s + 0x700, s + 0x740, 0, 0, 0, 0}) ==
          259);

    win32_set_file_ops(nullptr, nullptr);
    mem_shutdown();
    std::error_code error;
    std::filesystem::remove_all(root, error);
    std::printf("win32 files: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
