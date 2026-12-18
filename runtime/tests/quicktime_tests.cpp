// QuickTime.qts: the start-up handshake answers as QuickTime 6.5, every other
// call fails. Calls go in as QTML's client glue makes them: the selector in
// EAX, C arguments on the stack.
#include "../imports.h"
#include "../loader.h"
#include "../memory.h"
#include "../win32.h"
#include "../../platform/os.h"
#include "../guest.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <string>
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
// A QuickTime file's atoms: big-endian size, type, body.
static void atom(std::vector<uint8_t> &out, const char *type, const std::vector<uint8_t> &body) {
    const uint32_t size = uint32_t(body.size() + 8);
    for (int shift = 24; shift >= 0; shift -= 8)
        out.push_back(uint8_t(size >> shift));
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), body.begin(), body.end());
}
static void be32(std::vector<uint8_t> &out, size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        out[at + i] = uint8_t(v >> (24 - 8 * i));
}
// A film of 1200 units at 600 a second, one 320x240 video track.
static std::vector<uint8_t> film_bytes() {
    std::vector<uint8_t> mvhd(100, 0), tkhd(84, 0), hdlr(24, 0), mdia, trak, moov, file;
    be32(mvhd, 12, 600);
    be32(mvhd, 16, 1200);
    be32(tkhd, 76, 320u << 16);
    be32(tkhd, 80, 240u << 16);
    memcpy(&hdlr[8], "vide", 4);
    atom(mdia, "hdlr", hdlr);
    atom(trak, "tkhd", tkhd);
    atom(trak, "mdia", mdia);
    atom(moov, "mvhd", mvhd);
    atom(moov, "trak", trak);
    atom(file, "ftyp", std::vector<uint8_t>{'q', 't', ' ', ' ', 0, 0, 0, 0});
    atom(file, "moov", moov);
    return file;
}
// The callback a client sets with CallMeWhen: counts its calls.
static int g_called;
static uint32_t g_called_ref;
static void time_callback(X86 *c) {
    ++g_called;
    g_called_ref = rd32(c->r[R_ESP] + 8);
    c->eip = rd32(c->r[R_ESP]);
    c->r[R_ESP] += 4;
    recomp_return(c);
}
// A decoder standing in for the host's: a 4x2 film, red for its first half
// second and blue after, and a record of its sound.
static struct {
    int opened = 0, closed = 0, plays = 0, stops = 0;
    double sound_from = -1;
    int volume = 0;
    uint32_t pixels[8];
} g_fake;
static void *fake_open(const char *path) {
    ++g_fake.opened;
    return std::strstr(path, "logo.mov") ? &g_fake : nullptr;
}
static void fake_close(void *) {
    ++g_fake.closed;
}
static bool fake_frame(void *, double seconds, const uint32_t **argb, int32_t *w, int32_t *h,
                       uint32_t *serial) {
    const uint32_t colour = seconds < 0.5 ? 0xffff0000u : 0xff0000ffu;
    for (uint32_t &p : g_fake.pixels)
        p = colour;
    *argb = g_fake.pixels;
    *w = 4;
    *h = 2;
    *serial = seconds < 0.5 ? 1 : 2;
    return true;
}
static void fake_play(void *, double seconds, int volume) {
    ++g_fake.plays;
    g_fake.sound_from = seconds;
    g_fake.volume = volume;
}
static void fake_stop(void *) {
    ++g_fake.stops;
}
static const QuickTimeFilmCodec g_fake_codec = {fake_open, fake_close, fake_frame, fake_play,
                                                fake_stop};

// MOV EAX,selector / JMP [theQuickTimeDispatcher] from a cdecl call site.
static uint32_t dispatch(X86 *c, uint32_t selector, std::initializer_list<uint32_t> args) {
    const uint32_t tramp = imports_resolve("QuickTime.qts", "theQuickTimeDispatcher");
    const uint32_t before = c->r[R_ESP];
    uint32_t esp = before - uint32_t(args.size()) * 4;
    uint32_t at = esp;
    for (uint32_t a : args) {
        wr32(at, a);
        at += 4;
    }
    esp -= 4;
    wr32(esp, 0); // return address
    c->r[R_ESP] = esp;
    c->r[R_EAX] = selector;
    imports_dispatch(c, tramp);
    CHECK(c->r[R_ESP] == before - uint32_t(args.size()) * 4); // the caller pops
    c->r[R_ESP] = before;
    return c->r[R_EAX];
}

int main() {
    mem_init();
    imports_init();
    win32_init(".");
    X86 *c = loader_context();
    loader_init_context(c);
    const uint32_t s = heap_alloc(0x1000, true);
    // The library loads, and offers the three exports the glue looks up.
    gm_put_str(s, "QuickTime.qts", 32);
    const uint32_t module = guest_call(c, imports_resolve("kernel32.dll", "LoadLibraryA"), s);
    CHECK(module != 0);
    for (const char *name :
         {"theQuickTimeDispatcher", "_CallComponent", "_CallComponentFunctionWithStorage"}) {
        gm_put_str(s + 0x40, name, 64);
        CHECK(guest_call(c, imports_resolve("kernel32.dll", "GetProcAddress"), module, s + 0x40) !=
              0);
    }
    CHECK(dispatch(c, 0x001d0008, {0}) == 0); // InitializeQTML
    CHECK(dispatch(c, 0x00020001, {}) == 0);  // EnterMovies
    wr32(s + 0x80, 0xa5a5a5a5);
    CHECK(dispatch(c, 0x00110001, {0x7174696d, s + 0x80}) == 0); // Gestalt('qtim')
    CHECK(rd32(s + 0x80) == 0x06508000);
    wr32(s + 0x80, 0xa5a5a5a5);
    CHECK(dispatch(c, 0x00110001, {0x71747672, s + 0x80}) == uint32_t(-5551)); // 'qtvr''
    CHECK(rd32(s + 0x80) == 0xa5a5a5a5);
    CHECK(dispatch(c, 0x00999999, {s + 0x80}) == 0); // anything else: nothing

    // QuickDraw rectangles: a Mac Rect is top, left, bottom, right.
    dispatch(c, 0x001e0025, {s + 0x90, 0xffffffb0u, 0xffffffc4u, 0x50, 0x3c}); // SetRect
    CHECK(rd16(s + 0x90) == 0xffc4 && rd16(s + 0x92) == 0xffb0 && rd16(s + 0x94) == 0x3c &&
          rd16(s + 0x96) == 0x50);
    dispatch(c, 0x001e0026, {s + 0x90, 0x50, 0x3c}); // OffsetRect(dh, dv)
    CHECK(rd16(s + 0x90) == 0 && rd16(s + 0x92) == 0 && rd16(s + 0x94) == 0x78 &&
          rd16(s + 0x96) == 0xa0);

    // Memory Manager handles.
    const uint32_t handle = dispatch(c, 0x00150008, {12}); // NewHandle
    CHECK(handle != 0 && rd32(handle) != 0);
    CHECK(dispatch(c, 0x00150034, {handle}) == 12); // GetHandleSize
    dispatch(c, 0x00150032, {handle});              // DisposeHandle
    CHECK(dispatch(c, 0x00150034, {handle}) == 0);

    // A film opens from its path, with its own header's numbers, and is over.
    std::string root = std::string(os_temp_dir()) + "/recomp-quicktime-XXXXXX";
    CHECK(os_mkdtemp(root.data()) == 0);
    g_root = root;
    win32_set_file_ops(resolver, nullptr);
    {
        const std::vector<uint8_t> bytes = film_bytes();
        FILE *f = fopen((root + "/logo.mov").c_str(), "wb");
        CHECK(f && fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size());
        if (f)
            fclose(f);
    }
    const uint32_t name = s + 0x200, spec = s + 0x300, ref = s + 0x420, movie_out = s + 0x424;
    wr8(name, 8);
    memcpy(g_mem + name + 1, "logo.mov", 8);
    CHECK(dispatch(c, 0x000f00e2, {0, 0, name, spec}) == 0);                 // FSMakeFSSpec
    CHECK(dispatch(c, 0x00020192, {spec, ref, 1}) == 0);                     // OpenMovieFile
    CHECK(dispatch(c, 0x000200f0, {movie_out, rd16(ref), 0, 0, 0, 0}) == 0); // NewMovieFromFile
    const uint32_t movie = rd32(movie_out);
    CHECK(movie != 0);
    dispatch(c, 0x000200d5, {rd16(ref)});            // CloseMovieFile
    CHECK(dispatch(c, 0x00020029, {movie}) == 600);  // GetMovieTimeScale
    CHECK(dispatch(c, 0x0002002b, {movie}) == 1200); // GetMovieDuration
    CHECK(dispatch(c, 0x00020039, {movie, s + 0x440}) == 1200 && rd32(s + 0x448) == 600);
    CHECK(dispatch(c, 0x000200dd, {movie}) == 1); // IsMovieDone
    dispatch(c, 0x000200f9, {movie, s + 0x460});  // GetMovieBox
    CHECK(rd16(s + 0x464) == 240 && rd16(s + 0x466) == 320);
    gm_put_str(name, "", 4);
    wr8(name, 7);
    memcpy(g_mem + name + 1, "gone.mv", 7);
    CHECK(dispatch(c, 0x000f00e2, {0, 0, name, spec}) == uint32_t(-43)); // fnfErr
    CHECK(dispatch(c, 0x00020192, {spec, ref, 1}) == uint32_t(-43));

    // ConvertTimeScale: 1200 at 600 a second is 120 ticks (a 64-bit value,
    // low word first, then scale and base).
    wr32(s + 0x4a0, 1200);
    wr32(s + 0x4a4, 0);
    wr32(s + 0x4a8, 600);
    wr32(s + 0x4ac, 0);
    dispatch(c, 0x000200b7, {s + 0x4a0, 60});
    CHECK(rd32(s + 0x4a0) == 120 && rd32(s + 0x4a4) == 0 && rd32(s + 0x4a8) == 60);

    // Its controller reports the end as the current time.
    const uint32_t controller = dispatch(c, 0x0002018a, {movie, s + 0x460, 0});
    CHECK(controller != 0);
    wr8(s + 0x480, 0);
    wr8(s + 0x481, 4);
    wr16(s + 0x482, 0x16); // MCGetCurrentTime(mc, TimeScale *)
    wr32(s + 0x484, s + 0x490);
    CHECK(dispatch(c, 0x00010000, {controller, s + 0x480}) == 1200 && rd32(s + 0x490) == 600);
    CHECK(dispatch(c, 0x00010000, {0x1234, s + 0x480}) == uint32_t(-2009));

    // A callback at a time comes due at once, on the next call after it is set.
    static const uint32_t addresses[] = {0x00390000};
    static void (*const functions[])(X86 *) = {time_callback};
    static RecompHookFn hooks[1]{};
    static uint8_t hooked[1]{};
    static const RecompModule callbacks = {"quicktime-test", 0x00390000, 0x00390010, addresses, 1,
                                           functions,        hooks,      hooked,     nullptr,   0,
                                           nullptr};
    recomp_module_register(&callbacks);
    const uint32_t base = dispatch(c, 0x00020012, {movie});      // GetMovieTimeBase
    const uint32_t at_time = dispatch(c, 0x000200eb, {base, 1}); // NewCallBack(callBackAtTime)
    const uint32_t jump = dispatch(c, 0x000200eb, {base, 3});    // callBackAtTimeJump
    CHECK(at_time && jump);
    dispatch(c, 0x000200b8, {jump, 0x00390000, 0x77, 0, 0, 0}); // CallMeWhen
    dispatch(c, 0x000200b8, {at_time, 0x00390000, 0x55, 1, 600, 600});
    CHECK(g_called == 0);
    dispatch(c, 0x00020005, {movie, 0}); // MoviesTask
    CHECK(g_called == 1 && g_called_ref == 0x55);
    dispatch(c, 0x00020005, {movie, 0});
    CHECK(g_called == 1); // once, and never the time jump
    dispatch(c, 0x000200ec, {at_time});
    dispatch(c, 0x000200ec, {jump});
    dispatch(c, 0x00020023, {movie}); // DisposeMovie
    CHECK(dispatch(c, 0x0002002b, {movie}) == 0);
    // A film the host decodes plays: its clock runs at the controller's rate,
    // its pictures are drawn at its box into its graphics world, its sound
    // follows the clock, and at its end it stops.
    quicktime_set_film_codec(&g_fake_codec);
    wr8(name, 8);
    memcpy(g_mem + name + 1, "logo.mov", 8);
    CHECK(dispatch(c, 0x000f00e2, {0, 0, name, spec}) == 0);
    CHECK(dispatch(c, 0x00020192, {spec, ref, 1}) == 0);
    CHECK(dispatch(c, 0x000200f0, {movie_out, rd16(ref), 0, 0, 0, 0}) == 0);
    const uint32_t film = rd32(movie_out);
    CHECK(film != 0 && g_fake.opened == 1);
    CHECK(dispatch(c, 0x00020039, {film, 0}) == 0); // GetMovieTime: at the start
    CHECK(dispatch(c, 0x000200dd, {film}) == 0);    // not done
    // A 32-bit top-down DIB section of 16x8 as its world, the film's box
    // moved to (4, 2) by a translation matrix (X2Fix answers in EAX).
    const uint32_t bmi = s + 0x600, bits_out = s + 0x640, world_out = s + 0x644;
    memset(g_mem + bmi, 0, 40);
    wr32(bmi, 40);
    wr32(bmi + 4, 16);
    wr32(bmi + 8, uint32_t(-8));
    wr16(bmi + 12, 1);
    wr16(bmi + 14, 32);
    const uint32_t dib_args[] = {0, bmi, 0, bits_out, 0, 0};
    const uint32_t dib =
        guest_call(c, imports_resolve("gdi32.dll", "CreateDIBSection"), dib_args, 6);
    CHECK(dib != 0 && rd32(bits_out) != 0);
    const uint32_t bits = rd32(bits_out);
    CHECK(dispatch(c, 0x00170001, {world_out, 0, 0, 0, dib, 0}) == 0); // NewGWorldFromHBITMAP
    dispatch(c, 0x00020016, {film, rd32(world_out), 0});               // SetMovieGWorld
    const uint32_t matrix = s + 0x680, fixed = s + 0x6b0, number = s + 0x6b8;
    dispatch(c, 0x00040015, {matrix}); // SetIdentityMatrix
    const double four = 4.0, two = 2.0;
    memcpy(g_mem + number, &four, 8);
    const uint32_t dx = dispatch(c, 0x00100011, {fixed, number});
    memcpy(g_mem + number, &two, 8);
    const uint32_t dy = dispatch(c, 0x00100011, {fixed, number});
    CHECK(dx == 0x40000 && dy == 0x20000);
    CHECK(dispatch(c, 0x00100002, {0x18000, 0x20000}) == 0x30000); // FixMul(1.5, 2)
    dispatch(c, 0x00040019, {matrix, dx, dy});                     // TranslateMatrix
    dispatch(c, 0x00020032, {film, matrix});                       // SetMovieMatrix
    dispatch(c, 0x000200f9, {film, s + 0x460});                    // GetMovieBox
    CHECK(rd16(s + 0x460) == 2 && rd16(s + 0x462) == 4 && rd16(s + 0x464) == 242 &&
          rd16(s + 0x466) == 324);
    // Smaller, so the picture fits the 16x8 bitmap: a box of 8x4 at (4, 2).
    wr16(s + 0x460, 2);
    wr16(s + 0x462, 4);
    wr16(s + 0x464, 6);
    wr16(s + 0x466, 12);
    dispatch(c, 0x000200fa, {film, s + 0x460}); // SetMovieBox
    dispatch(c, 0x00020005, {film, 0});         // MoviesTask: the first picture
    auto pixel = [&](int x, int y) { return rd32(bits + uint32_t(y * 16 + x) * 4) & 0xffffff; };
    CHECK(pixel(4, 2) == 0xff0000 && pixel(11, 5) == 0xff0000);
    CHECK(pixel(3, 2) == 0 && pixel(12, 5) == 0 && pixel(4, 6) == 0); // only the box
    // The controller plays it: mcActionPlay at 1.0 (an action and its value).
    const uint32_t mc = dispatch(c, 0x0002018a, {film, s + 0x460, 0});
    auto action = [&](uint32_t what, uint32_t value) {
        wr8(s + 0x4c0, 0);
        wr8(s + 0x4c1, 8);
        wr16(s + 0x4c2, 9); // MCDoAction
        wr32(s + 0x4c4, what);
        wr32(s + 0x4c8, value);
        return dispatch(c, 0x00010000, {mc, s + 0x4c0});
    };
    // The controller's bounds hold the film and its 16-pixel bar below.
    wr16(s + 0x4f0, 2);
    wr16(s + 0x4f2, 4);
    wr16(s + 0x4f4, 22);
    wr16(s + 0x4f6, 12);
    wr8(s + 0x4c0, 0);
    wr8(s + 0x4c1, 4);
    wr16(s + 0x4c2, 0x11); // MCSetControllerBoundsRect
    wr32(s + 0x4c4, s + 0x4f0);
    dispatch(c, 0x00010000, {mc, s + 0x4c0});
    dispatch(c, 0x000200f9, {film, s + 0x4f8}); // GetMovieBox
    CHECK(rd16(s + 0x4f8) == 2 && rd16(s + 0x4fa) == 4 && rd16(s + 0x4fc) == 6 &&
          rd16(s + 0x4fe) == 12);
    action(8, 0x10000);
    CHECK(g_fake.plays == 1 && g_fake.sound_from == 0 && g_fake.volume == 0x100);
    action(42, s + 0x4d0); // mcActionGetPlayRate
    CHECK(rd32(s + 0x4d0) == 0x10000);
    os_sleep_us(700 * 1000);
    const uint32_t now = dispatch(c, 0x00020039, {film, 0});
    CHECK(now >= 400 && now < 1200); // 0.7 s at 600 a second, give or take
    dispatch(c, 0x00020005, {0, 0}); // MoviesTask for every film: blue now
    CHECK(pixel(4, 2) == 0x0000ff);
    // MCIsPlayerEvent and the controller's info while it plays.
    wr8(s + 0x4c0, 0);
    wr8(s + 0x4c1, 4);
    wr16(s + 0x4c2, 0x25); // MCGetControllerInfo
    wr32(s + 0x4c4, s + 0x4d4);
    dispatch(c, 0x00010000, {mc, s + 0x4c0});
    CHECK(rd32(s + 0x4d4) & (1u << 6)); // mcInfoIsPlaying
    // To near its end (mcActionGoToTime, in ticks): the sound follows.
    wr32(s + 0x4e0, 118); // 118 ticks of 120 is 1180 of 1200
    wr32(s + 0x4e4, 0);
    wr32(s + 0x4e8, 60);
    wr32(s + 0x4ec, 0);
    action(12, s + 0x4e0);
    CHECK(g_fake.plays == 2 && g_fake.sound_from > 1.9 && g_fake.sound_from < 2.0);
    os_sleep_us(100 * 1000);
    CHECK(dispatch(c, 0x000200dd, {film}) == 1);       // IsMovieDone
    CHECK(dispatch(c, 0x00020039, {film, 0}) == 1200); // stopped at its end
    CHECK(dispatch(c, 0x0002002c, {film}) == 0);       // GetMovieRate
    CHECK(g_fake.stops >= 1);
    wr8(s + 0x4c0, 0);
    wr8(s + 0x4c1, 4);
    wr16(s + 0x4c2, 0x25); // MCGetControllerInfo
    wr32(s + 0x4c4, s + 0x4d4);
    dispatch(c, 0x00010000, {mc, s + 0x4c0});
    CHECK(!(rd32(s + 0x4d4) & (1u << 6)));
    // Playing a film at its end starts it over; stopping it keeps its place.
    dispatch(c, 0x0002000b, {film}); // StartMovie
    CHECK(dispatch(c, 0x00020039, {film, 0}) < 120);
    dispatch(c, 0x0002000c, {film}); // StopMovie
    const uint32_t kept = dispatch(c, 0x00020039, {film, 0});
    os_sleep_us(50 * 1000);
    CHECK(dispatch(c, 0x00020039, {film, 0}) == kept);
    dispatch(c, 0x00020023, {film}); // DisposeMovie
    CHECK(g_fake.closed == 1);
    quicktime_set_film_codec(nullptr);

    win32_set_file_ops(nullptr, nullptr);
    std::error_code error;
    std::filesystem::remove_all(root, error);
    mem_shutdown();
    std::printf("quicktime: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
