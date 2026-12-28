// QuickTime for Windows (QTML): films that open and are already over.
//
// QuickTime 6's QuickTime.qts exports three entry points a client links:
// every Toolbox call goes through theQuickTimeDispatcher with its selector
// in EAX (high word the manager, low word the call), and component calls
// through _CallComponent and _CallComponentFunctionWithStorage. The client
// glue (QTMLClient.lib, linked into Director's QT6Asset.x32 and every other
// QuickTime client) is a stub per call: MOV EAX,selector / JMP
// [theQuickTimeDispatcher], C calling convention, the caller's arguments
// left in place. The Movie Toolbox's low words are the Mac selectors
// (EnterMovies 1, DisposeMovie 0x23, NewMovieFromFile 0xF0, ...); the other
// managers' were read from QT6Asset's use of them.
//
// What is here is enough for a program to find QuickTime 6.5 and play a
// film: the start-up handshake, the Memory Manager's handles, graphics worlds
// over a DIB section or a window, films whose time scale, duration and size
// come from the file's own movie header, and a movie controller. A film the
// host can decode (QuickTimeFilmCodec, FFmpeg with the DirectX shims) plays:
// its clock runs from the host's while its rate is not zero, its pictures are
// drawn into its graphics world at its box as the client gives QuickTime time
// (MoviesTask, the controller's idle), and its soundtrack plays on a host
// voice. One the host cannot decode opens already over, at its end. Calls
// not modelled log once and answer 0, the "nothing" of every Toolbox call
// here (noErr, a null handle, no time).
#include "imports.h"
#include "memory.h"
#include "gdi_image.h"
#include "gdi32_internal.h"
#include "win32.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {
// Selectors: the manager in the high word.
enum : uint32_t {
    // Movie Toolbox (0x0002).
    ENTER_MOVIES = 0x00020001,
    MOVIES_TASK = 0x00020005,
    PREROLL_MOVIE = 0x00020006,
    START_MOVIE = 0x0002000b,
    STOP_MOVIE = 0x0002000c,
    GO_TO_BEGINNING_OF_MOVIE = 0x0002000d,
    UPDATE_MOVIE = 0x0002001f,
    GET_MOVIE_RATE = 0x0002002c,
    SET_MOVIE_RATE = 0x0002002d,
    GET_MOVIE_VOLUME = 0x0002002e,
    SET_MOVIE_VOLUME = 0x0002002f,
    SET_MOVIE_MATRIX = 0x00020032,
    SET_MOVIE_TIME = 0x0002003c,
    SET_MOVIE_TIME_VALUE = 0x0002003d,
    GET_MOVIE_GWORLD = 0x00020015,
    SET_MOVIE_GWORLD = 0x00020016,
    DISPOSE_MOVIE = 0x00020023,
    GET_MOVIE_TIME_SCALE = 0x00020029,
    GET_MOVIE_DURATION = 0x0002002b,
    GET_MOVIE_MATRIX = 0x00020031,
    GET_MOVIE_SELECTION = 0x00020037,
    GET_MOVIE_TIME = 0x00020039,
    GET_MOVIE_TRACK_COUNT = 0x0002003f,
    CLOSE_MOVIE_FILE = 0x000200d5,
    IS_MOVIE_DONE = 0x000200dd,
    NEW_MOVIE_FROM_FILE = 0x000200f0,
    GET_MOVIE_BOX = 0x000200f9,
    SET_MOVIE_BOX = 0x000200fa,
    NEW_MOVIE = 0x00020187,
    NEW_MOVIE_CONTROLLER = 0x0002018a, // (Movie, const Rect *, long flags)
    GET_MOVIE_TIME_BASE = 0x00020012,
    CONVERT_TIME_SCALE = 0x000200b7, // (TimeRecord *, TimeScale)
    NEW_CALLBACK = 0x000200eb,       // (TimeBase, short type)
    CALL_ME_WHEN = 0x000200b8,       // (QTCallBack, proc, refCon, flags, time, scale)
    CANCEL_CALLBACK = 0x000200b9,    // (QTCallBack)
    DISPOSE_CALLBACK = 0x000200ec,   // (QTCallBack)
    OPEN_MOVIE_FILE = 0x00020192,
    NEW_ALIAS_MINIMAL = 0x00020201, // (const FSSpec *, AliasHandle *)
    NEW_MOVIE_FROM_DATA_REF = 0x00020220,
    // Component Manager (0x0001).
    CALL_COMPONENT = 0x00010000, // (ComponentInstance, ComponentParameters *)
    // File Manager (0x000f).
    FS_MAKE_FSSPEC = 0x000f00e2,
    // Fixed-point math (0x0010).
    FIX_MUL = 0x00100002,  // (Fixed, Fixed) -> Fixed
    FIX_TO_X = 0x00100010, // (double *out, Fixed *in)
    X_TO_FIX = 0x00100011, // (Fixed *out, double *in)
    // Gestalt (0x0011).
    GESTALT = 0x00110001,
    // Memory Manager (0x0015).
    NEW_HANDLE = 0x00150008,
    H_LOCK = 0x00150019,
    H_UNLOCK = 0x0015001a,
    DISPOSE_HANDLE = 0x00150032,
    GET_HANDLE_SIZE = 0x00150034,
    BLOCK_MOVE = 0x0015003e, // (src, dst, size)
    // QTML graphics worlds (0x0017) and GWorlds (0x001c).
    NEW_GWORLD_FROM_HBITMAP = 0x00170001,
    LOCK_PIXELS = 0x001c0002,
    DISPOSE_GWORLD = 0x001c0005,
    GET_GWORLD = 0x001c0006,
    SET_GWORLD = 0x001c0007,
    GET_GWORLD_PIXMAP = 0x001c0018,
    // QTML proper (0x001d).
    CREATE_PORT_ASSOCIATION = 0x001d0001,
    INITIALIZE_QTML = 0x001d0008,
    QTML_CREATE_MUTEX = 0x001d0033,
    // Matrices (0x0004, ImageCompression's).
    SET_IDENTITY_MATRIX = 0x00040015, // (MatrixRecord *)
    SCALE_MATRIX = 0x00040017,        // (m, Fixed sx, Fixed sy, Fixed aboutX, Fixed aboutY)
    TRANSLATE_MATRIX = 0x00040019,    // (m, Fixed dx, Fixed dy)
    // QuickDraw (0x001e).
    SET_RECT = 0x001e0025,    // (Rect *, short left, top, right, bottom)
    OFFSET_RECT = 0x001e0026, // (Rect *, short dh, short dv)
};
// Movie controller component calls (ComponentParameters.what).
constexpr uint32_t MC_IS_PLAYER_EVENT = 0x07, MC_DO_ACTION = 0x09, MC_SET_CONTROLLER_PORT = 0x0c,
                   MC_SET_CONTROLLER_BOUNDS_RECT = 0x11, MC_GET_CURRENT_TIME = 0x16, MC_DRAW = 0x18,
                   MC_IDLE = 0x1a, MC_GET_CONTROLLER_INFO = 0x25;
// mcAction codes and the controller-info flags.
constexpr uint32_t MC_ACTION_IDLE = 1, MC_ACTION_DRAW = 2, MC_ACTION_PLAY = 8,
                   MC_ACTION_GO_TO_TIME = 12, MC_ACTION_SET_VOLUME = 14, MC_ACTION_GET_VOLUME = 15,
                   MC_ACTION_SET_LOOPING = 21, MC_ACTION_GET_LOOPING = 22,
                   MC_ACTION_GET_PLAY_RATE = 42, MC_ACTION_PREROLL_AND_PLAY = 55;
constexpr int16_t CONTROLLER_BAR = 16; // the standard controller's height
constexpr uint32_t MC_INFO_HAS_SOUND = 1u << 5, MC_INFO_IS_PLAYING = 1u << 6,
                   MC_INFO_IS_LOOPING = 1u << 7;
constexpr uint32_t GESTALT_QUICKTIME = 0x7174696d; // 'qtim'
// Gestalt's answer for QuickTime 6.5: major, minor/bug in BCD, release stage.
constexpr uint32_t QUICKTIME_6_5 = 0x06508000;
constexpr uint32_t GESTALT_UNDEF_SELECTOR = uint32_t(-5551);
constexpr uint32_t FNF_ERR = uint32_t(-43);
constexpr uint32_t MEM_FULL_ERR = uint32_t(-108);
constexpr uint32_t COULD_NOT_RESOLVE_DATA_REF = uint32_t(-2000);
constexpr uint32_t INVALID_MOVIE = uint32_t(-2010);
// An FSSpec here: vRefNum (2), parID (4), then the name as a Str255, which
// on Windows QTML carries a whole path. parID holds this file's token.
constexpr uint32_t FSSPEC_TOKEN = 0x51540000; // 'QT' in the high half
// A CGrafPort's portPixMap and portRect, and a PixMap's fields.
constexpr uint32_t PORT_BYTES = 0x6c, PORT_PIXMAP = 2, PORT_RECT = 16;
constexpr uint32_t PIXMAP_BYTES = 50;

const QuickTimeFilmCodec *g_codec = nullptr;

struct Film {
    std::string path;
    uint32_t time_scale = 600, duration = 0;
    int16_t width = 0, height = 0;
    int16_t box[4] = {0, 0, 0, 0}; // top, left, bottom, right
    uint32_t world = 0, device = 0;
    // A film the host decodes plays; without one it stands at its end.
    void *codec = nullptr;
    double rate = 0;        // 1.0 is normal speed
    int64_t anchor = 0;     // the movie time when the rate was last set
    uint32_t anchor_ms = 0; // and the host's clock then
    bool looping = false;
    int16_t volume = 0x100;
    // The movie matrix's scale and translation (16.16 in the guest).
    double sx = 1, sy = 1, tx = 0, ty = 0;
    uint32_t drawn = 0; // the serial of the picture last drawn, 0 for none
};
struct State {
    std::vector<std::string> specs;        // FSMakeFSSpec paths, by token
    std::map<uint16_t, std::string> files; // OpenMovieFile ref numbers
    uint16_t next_ref = 1;
    std::map<uint32_t, Film> films;           // by guest Movie
    std::map<uint32_t, uint32_t> handles;     // guest Handle -> size
    std::map<uint32_t, uint32_t> controllers; // guest controller -> its Movie
    struct CallBack {
        uint32_t movie = 0, type = 0, proc = 0, ref_con = 0;
        bool armed = false;
    };
    std::map<uint32_t, CallBack> callbacks; // guest QTCallBack -> its state
    uint32_t port = 0, device = 0;          // GetGWorld/SetGWorld
    std::map<uint32_t, uint32_t> windows;   // port association -> its HWND
};
State &state() {
    static State s;
    return s;
}

uint32_t be32(const std::vector<uint8_t> &b, size_t at) {
    return uint32_t(b[at]) << 24 | uint32_t(b[at + 1]) << 16 | uint32_t(b[at + 2]) << 8 | b[at + 3];
}
// The movie header's time scale and duration and the first visual track's
// size, from the atoms of an uncompressed 'moov'. Anything else keeps the
// defaults: a film of no length, no picture.
void read_movie_header(const std::string &host, Film &film) {
    FILE *f = fopen(host.c_str(), "rb");
    if (!f)
        return;
    std::vector<uint8_t> moov;
    uint8_t head[16];
    long at = 0;
    while (fseek(f, at, SEEK_SET) == 0 && fread(head, 1, 8, f) == 8) {
        uint64_t size =
            uint32_t(head[0]) << 24 | uint32_t(head[1]) << 16 | uint32_t(head[2]) << 8 | head[3];
        uint32_t header = 8;
        if (size == 1) {
            if (fread(head + 8, 1, 8, f) != 8)
                break;
            size = 0;
            for (int i = 8; i < 16; ++i)
                size = size << 8 | head[i];
            header = 16;
        }
        if (size < header)
            break;
        if (!memcmp(head + 4, "moov", 4) && size < (64u << 20)) {
            moov.resize(size_t(size - header));
            if (fread(moov.data(), 1, moov.size(), f) != moov.size())
                moov.clear();
            break;
        }
        at += long(size);
    }
    fclose(f);
    // Walk moov's children: mvhd, and each trak's tkhd and hdlr.
    auto walk = [&](size_t from, size_t to, auto &&visit) {
        for (size_t p = from; p + 8 <= to;) {
            uint32_t size = be32(moov, p);
            if (size < 8 || p + size > to)
                break;
            visit(p, size, std::string(reinterpret_cast<const char *>(&moov[p + 4]), 4));
            p += size;
        }
    };
    walk(0, moov.size(), [&](size_t p, uint32_t size, const std::string &type) {
        if (type == "mvhd" && size >= 32) {
            const bool v1 = moov[p + 8] == 1;
            film.time_scale = be32(moov, p + (v1 ? 28 : 20));
            film.duration = v1 ? be32(moov, p + 36) : be32(moov, p + 24);
            if (!film.time_scale)
                film.time_scale = 600;
        } else if (type == "trak") {
            int32_t w = 0, h = 0;
            bool visual = false;
            walk(p + 8, p + size, [&](size_t q, uint32_t qsize, const std::string &inner) {
                if (inner == "tkhd" && qsize >= 92 && moov[q + 8] == 0) {
                    w = int32_t(be32(moov, q + 8 + 76)) >> 16;
                    h = int32_t(be32(moov, q + 8 + 80)) >> 16;
                }
                if (inner == "mdia")
                    walk(q + 8, q + qsize, [&](size_t r, uint32_t rsize, const std::string &leaf) {
                        if (leaf == "hdlr" && rsize >= 20 && !memcmp(&moov[r + 16], "vide", 4))
                            visual = true;
                    });
            });
            if (visual && !film.width) {
                film.width = int16_t(w);
                film.height = int16_t(h);
            }
        }
    });
    film.box[2] = film.height;
    film.box[3] = film.width;
}

uint32_t new_handle(uint32_t size) {
    const uint32_t master = heap_alloc(4, true), data = heap_alloc(size ? size : 1, true);
    if (!master || !data) {
        if (master)
            heap_free(master);
        if (data)
            heap_free(data);
        return 0;
    }
    wr32(master, data);
    state().handles[master] = size;
    return master;
}
void dispose_handle(uint32_t handle) {
    auto it = state().handles.find(handle);
    if (it == state().handles.end())
        return;
    heap_free(rd32(handle));
    heap_free(handle);
    state().handles.erase(it);
}
void put_rect(uint32_t at, const int16_t r[4]) {
    if (at && gm_valid(at, 8))
        for (int i = 0; i < 4; ++i)
            wr16(at + 2 * i, uint16_t(r[i]));
}

// A graphics world over a DIB section: a CGrafPort whose PixMap (a handle,
// as GetGWorldPixMap returns it) points at the bitmap's own rows.
uint32_t new_world(uint32_t bitmap) {
    const uint32_t port = heap_alloc(PORT_BYTES, true), pixmap = new_handle(PIXMAP_BYTES);
    if (!port || !pixmap)
        return 0;
    uint32_t bits = 0, stride = 0;
    int32_t w = 0, h = 0;
    uint16_t bpp = 0;
    if (bitmap && gdi_bitmap_layout(bitmap, &bits, &w, &h, &bpp, &stride)) {
        const int16_t bounds[4] = {0, 0, int16_t(h < 0 ? -h : h), int16_t(w)};
        const uint32_t pm = rd32(pixmap);
        wr32(pm, bits);
        wr16(pm + 4, uint16_t(0x8000 | (stride & 0x3fff)));
        put_rect(pm + 6, bounds);
        wr32(pm + 22, 72u << 16); // hRes
        wr32(pm + 26, 72u << 16); // vRes
        wr16(pm + 30, bpp > 8 ? 16 : 0);
        wr16(pm + 32, bpp);
        wr16(pm + 34, bpp > 8 ? 3 : 1);
        wr16(pm + 36, bpp == 32 || bpp == 24 ? 8 : bpp == 16 ? 5 : bpp);
        put_rect(port + PORT_RECT, bounds);
    }
    wr16(port + 6, 0xc000); // portVersion: a color port
    wr32(port + PORT_PIXMAP, pixmap);
    return port;
}

uint32_t film_of(X86 *c, int i) {
    const uint32_t movie = arg(c, i);
    return state().films.count(movie) ? movie : 0;
}
uint32_t new_film(const std::string &path) {
    const uint32_t movie = heap_alloc(16, true);
    if (!movie)
        return 0;
    Film film;
    film.path = path;
    if (!path.empty()) {
        const std::string host = win32_host_path_op(path, WIN32_FILE_READ);
        if (!host.empty()) {
            read_movie_header(host, film);
            if (g_codec)
                film.codec = g_codec->open(host.c_str());
            if (film.codec)
                LOGV("QuickTime: %s plays (%u at %u a second, %dx%d)", path.c_str(), film.duration,
                     film.time_scale, film.width, film.height);
        }
    }
    film.world = state().port;
    film.device = state().device;
    state().films[movie] = film;
    return movie;
}

// --- A film's clock ---------------------------------------------------------
// Movie time runs from the host's clock while the rate is not zero. A film
// that reaches its end stops there (or starts over, looping); a film with
// nothing to decode is always at its end.
int64_t film_time(const Film &film) {
    if (!film.codec)
        return film.duration;
    if (film.rate == 0)
        return film.anchor;
    const double elapsed = double(uint32_t(host_millis() - film.anchor_ms)) / 1000.0;
    const int64_t t = film.anchor + int64_t(std::floor(elapsed * film.rate * film.time_scale));
    if (film.looping && film.duration)
        return ((t % int64_t(film.duration)) + film.duration) % film.duration;
    return std::clamp<int64_t>(t, 0, film.duration);
}
double film_seconds(const Film &film, int64_t t) {
    return film.time_scale ? double(t) / film.time_scale : 0;
}
void film_sound(Film &film) {
    if (!film.codec || !g_codec)
        return;
    if (film.rate > 0 && film_time(film) < int64_t(film.duration))
        g_codec->play_sound(film.codec, film_seconds(film, film_time(film)), film.volume);
    else
        g_codec->stop_sound(film.codec);
}
// Re-anchors the clock at the time it shows now, then applies the change.
void film_set_rate(Film &film, double rate) {
    if (!film.codec)
        return;
    film.anchor = film_time(film);
    film.anchor_ms = host_millis();
    if (rate > 0 && !film.looping && film.anchor >= int64_t(film.duration))
        film.anchor = 0; // playing a film at its end starts it over
    film.rate = rate;
    LOGV("QuickTime: %s at rate %g from %lld (host %u)", film.path.c_str(), rate,
         (long long)film.anchor, host_millis());
    film_sound(film);
}
void film_set_time(Film &film, int64_t t) {
    if (!film.codec)
        return;
    film.anchor = std::clamp<int64_t>(t, 0, film.duration);
    film.anchor_ms = host_millis();
    film_sound(film);
}
// A playing film that has come to its end stops: its rate drops to zero.
void film_check_end(Film &film) {
    if (film.codec && film.rate != 0 && !film.looping &&
        film_time(film) >= int64_t(film.duration)) {
        film.anchor = film.duration;
        film.anchor_ms = host_millis();
        film.rate = 0;
        LOGV("QuickTime: %s is over (host %u)", film.path.c_str(), host_millis());
        if (g_codec)
            g_codec->stop_sound(film.codec);
    }
}
bool film_done(const Film &film) {
    return !film.codec || (!film.looping && film_time(film) >= int64_t(film.duration));
}
void film_update_box(Film &film) {
    const double l = film.tx, t = film.ty;
    film.box[0] = int16_t(std::lround(t));
    film.box[1] = int16_t(std::lround(l));
    film.box[2] = int16_t(std::lround(t + film.height * film.sy));
    film.box[3] = int16_t(std::lround(l + film.width * film.sx));
}

// --- Drawing -------------------------------------------------------------------
// The current picture into the film's graphics world at its box, scaled to it.
// A world over a window (CreatePortAssociation) is drawn through the window's
// DC; one over a DIB section is written into the bitmap's own rows.
void film_draw(Film &film, bool force) {
    if (!film.codec || !g_codec)
        return;
    const uint32_t *argb = nullptr;
    int32_t w = 0, h = 0;
    uint32_t serial = 0;
    if (!g_codec->frame(film.codec, film_seconds(film, film_time(film)), &argb, &w, &h, &serial) ||
        !argb || w <= 0 || h <= 0)
        return;
    if (serial == film.drawn && !force)
        return;
    film.drawn = serial;
    const int32_t top = film.box[0], left = film.box[1];
    const int32_t bw = film.box[3] - film.box[1], bh = film.box[2] - film.box[0];
    if (bw <= 0 || bh <= 0 || bw > 8192 || bh > 8192)
        return;
    GdiImage image;
    image.width = bw;
    image.height = bh;
    image.pixels.resize(size_t(bw) * size_t(bh));
    for (int32_t y = 0; y < bh; ++y) {
        const uint32_t *row = argb + size_t(int64_t(y) * h / bh) * size_t(w);
        uint32_t *out = image.pixels.data() + size_t(y) * size_t(bw);
        for (int32_t x = 0; x < bw; ++x)
            out[x] = row[int64_t(x) * w / bw] | 0xff000000u;
    }
    State &s = state();
    auto window = s.windows.find(film.world);
    if (window != s.windows.end()) {
        const uint32_t dc = gdi_window_dc(window->second);
        if (dc) {
            gdi_draw_image(dc, image, left, top, bw, bh);
            gdi_release_window_dc(window->second, dc);
        }
        return;
    }
    // A world over bitmap rows: 32, 24 or 16 (5-5-5) bits a pixel.
    const uint32_t port = film.world;
    if (!port || !gm_valid(port, PORT_BYTES))
        return;
    const uint32_t pixmap = rd32(port + PORT_PIXMAP);
    if (!pixmap || !gm_valid(pixmap, 4) || !gm_valid(rd32(pixmap), PIXMAP_BYTES))
        return;
    const uint32_t pm = rd32(pixmap), bits = rd32(pm);
    const uint32_t stride = rd16(pm + 4) & 0x3fff;
    const int32_t origin_y = int16_t(rd16(pm + 6)), origin_x = int16_t(rd16(pm + 8));
    const int32_t rows = int16_t(rd16(pm + 10)) - origin_y,
                  cols = int16_t(rd16(pm + 12)) - origin_x;
    const uint16_t bpp = rd16(pm + 32);
    if (!bits || (bpp != 32 && bpp != 24 && bpp != 16) || !gm_valid(bits, stride * uint32_t(rows)))
        return;
    for (int32_t y = 0; y < bh; ++y) {
        const int32_t py = top + y - origin_y;
        if (py < 0 || py >= rows)
            continue;
        for (int32_t x = 0; x < bw; ++x) {
            const int32_t px = left + x - origin_x;
            if (px < 0 || px >= cols)
                continue;
            const uint32_t c = image.pixels[size_t(y) * size_t(bw) + size_t(x)];
            const uint32_t at = bits + uint32_t(py) * stride;
            if (bpp == 32)
                wr32(at + 4 * uint32_t(px), c);
            else if (bpp == 24) {
                wr8(at + 3 * uint32_t(px), uint8_t(c));
                wr8(at + 3 * uint32_t(px) + 1, uint8_t(c >> 8));
                wr8(at + 3 * uint32_t(px) + 2, uint8_t(c >> 16));
            } else
                wr16(at + 2 * uint32_t(px),
                     uint16_t((c >> 9 & 0x7c00) | (c >> 6 & 0x3e0) | (c >> 3 & 0x1f)));
        }
    }
}
// QuickTime's time for the client's films: each playing one is drawn and
// stopped at its end.
void films_task(uint32_t only = 0) {
    for (auto &[movie, film] : state().films) {
        if (only && movie != only)
            continue;
        film_check_end(film);
        film_draw(film, false);
    }
}

// A film stands at its end, so a callback set for any time in it is due. It
// runs the next time the client calls QuickTime after setting it, as
// QuickTime runs callbacks from its own task time and never from inside
// CallMeWhen. Callbacks for rate changes and time jumps never come due.
constexpr uint32_t CALLBACK_AT_TIME = 1;
void run_due_callbacks(X86 *c) {
    for (auto &[cb, call] : state().callbacks) {
        if (!call.armed || (call.type & 0xff) != CALLBACK_AT_TIME || !call.proc)
            continue;
        call.armed = false;
        const uint32_t proc = call.proc, ref_con = call.ref_con, handle = cb;
        guest_call(c, proc, handle, ref_con);
        return; // the callback may have changed the table; the rest wait
    }
}

QuickTimeSoundHandler g_sound_handler = nullptr;

void dispatcher(X86 *c) {
    const uint32_t selector = c->r[R_EAX];
    if (selector != CALL_ME_WHEN) {
        const uint32_t saved = c->r[R_EAX];
        run_due_callbacks(c);
        c->r[R_EAX] = saved;
    }
    LOGV("QuickTime %08x(%08x, %08x, %08x, %08x, %08x, %08x)", selector, arg(c, 0), arg(c, 1),
         arg(c, 2), arg(c, 3), arg(c, 4), arg(c, 5));
    if ((selector >> 16) == 0x25 && g_sound_handler && g_sound_handler(c, selector))
        return;
    State &s = state();
    uint32_t result = 0;
    switch (selector) {
    case INITIALIZE_QTML:
    case ENTER_MOVIES:
        break;
    case GESTALT:
        if (arg(c, 0) != GESTALT_QUICKTIME) {
            result = GESTALT_UNDEF_SELECTOR;
            break;
        }
        if (arg(c, 1) && gm_valid(arg(c, 1), 4))
            wr32(arg(c, 1), QUICKTIME_6_5);
        break;
    case SET_RECT: {
        const int16_t r[4] = {int16_t(arg(c, 2)), int16_t(arg(c, 1)), int16_t(arg(c, 4)),
                              int16_t(arg(c, 3))};
        put_rect(arg(c, 0), r);
        break;
    }
    case OFFSET_RECT: {
        const uint32_t r = arg(c, 0);
        if (r && gm_valid(r, 8)) {
            const int16_t dh = int16_t(arg(c, 1)), dv = int16_t(arg(c, 2));
            wr16(r, uint16_t(int16_t(rd16(r)) + dv));
            wr16(r + 2, uint16_t(int16_t(rd16(r + 2)) + dh));
            wr16(r + 4, uint16_t(int16_t(rd16(r + 4)) + dv));
            wr16(r + 6, uint16_t(int16_t(rd16(r + 6)) + dh));
        }
        break;
    }
    case FIX_TO_X:
        if (gm_valid(arg(c, 0), 8) && gm_valid(arg(c, 1), 4)) {
            const double v = int32_t(rd32(arg(c, 1))) / 65536.0;
            memcpy(g_mem + arg(c, 0), &v, 8);
        }
        break;
    case FIX_MUL:
        // QT6Asset scales a sprite's movieRate by its own factor this way
        // before handing the rate to the controller.
        result = uint32_t(int32_t((int64_t(int32_t(arg(c, 0))) * int32_t(arg(c, 1))) >> 16));
        break;
    case X_TO_FIX:
        // Fixed X2Fix(double): the glue hands over where the answer goes and
        // where the double is, and its caller takes the answer from EAX.
        if (gm_valid(arg(c, 0), 4) && gm_valid(arg(c, 1), 8)) {
            double v;
            memcpy(&v, g_mem + arg(c, 1), 8);
            result = uint32_t(int32_t(v * 65536.0));
            wr32(arg(c, 0), result);
        }
        break;
    case NEW_HANDLE:
        result = new_handle(arg(c, 0));
        break;
    case H_LOCK:
    case H_UNLOCK:
        break;
    case DISPOSE_HANDLE:
        dispose_handle(arg(c, 0));
        break;
    case GET_HANDLE_SIZE: {
        auto it = s.handles.find(arg(c, 0));
        result = it == s.handles.end() ? 0 : it->second;
        break;
    }
    case BLOCK_MOVE:
        if (arg(c, 2) && gm_valid(arg(c, 0), arg(c, 2)) && gm_valid(arg(c, 1), arg(c, 2)))
            memmove(g_mem + arg(c, 1), g_mem + arg(c, 0), arg(c, 2));
        break;
    case NEW_GWORLD_FROM_HBITMAP: {
        const uint32_t out = arg(c, 0), world = new_world(arg(c, 4));
        if (!out || !gm_valid(out, 4) || !world) {
            result = MEM_FULL_ERR;
            break;
        }
        wr32(out, world);
        break;
    }
    case CREATE_PORT_ASSOCIATION:
        // (HWND, Ptr storage, long flags): a world drawn through the window.
        result = new_world(0);
        if (result && arg(c, 0))
            s.windows[result] = arg(c, 0);
        break;
    case GET_GWORLD:
        if (gm_valid(arg(c, 0), 4))
            wr32(arg(c, 0), s.port);
        if (arg(c, 1) && gm_valid(arg(c, 1), 4))
            wr32(arg(c, 1), s.device);
        break;
    case SET_GWORLD:
        s.port = arg(c, 0);
        s.device = arg(c, 1);
        break;
    case GET_GWORLD_PIXMAP:
        result = arg(c, 0) && gm_valid(arg(c, 0), PORT_BYTES) ? rd32(arg(c, 0) + PORT_PIXMAP) : 0;
        break;
    case LOCK_PIXELS:
        result = 1;
        break;
    case DISPOSE_GWORLD:
        break; // ports stay mapped: a film may still name one
    case QTML_CREATE_MUTEX:
        result = heap_alloc(4, true);
        break;
    case FS_MAKE_FSSPEC: {
        // (vRefNum, dirID, Str255 path, FSSpec *): the path is the whole name.
        const uint32_t name = arg(c, 2), spec = arg(c, 3);
        if (!name || !spec || !gm_valid(spec, 6 + 256)) {
            result = uint32_t(-50); // paramErr
            break;
        }
        const uint32_t length = rd8(name);
        std::string path(reinterpret_cast<const char *>(g_mem + name + 1), length);
        LOGV("QuickTime: FSMakeFSSpec(%s)", path.c_str());
        s.specs.push_back(path);
        wr16(spec, 0);
        wr32(spec + 2, FSSPEC_TOKEN | uint32_t(s.specs.size()));
        memmove(g_mem + spec + 6, g_mem + name, length + 1);
        result = win32_host_path_op(path, WIN32_FILE_READ).empty() ? FNF_ERR : 0;
        break;
    }
    case OPEN_MOVIE_FILE: {
        // (const FSSpec *, short *refNum, char permission)
        const uint32_t spec = arg(c, 0), ref = arg(c, 1);
        const uint32_t token = spec && gm_valid(spec, 6) ? rd32(spec + 2) : 0;
        const uint32_t index = token & 0xffff;
        if ((token & 0xffff0000u) != FSSPEC_TOKEN || !index || index > s.specs.size() ||
            win32_host_path_op(s.specs[index - 1], WIN32_FILE_READ).empty()) {
            result = FNF_ERR;
            break;
        }
        const uint16_t refnum = s.next_ref++;
        s.files[refnum] = s.specs[index - 1];
        if (ref && gm_valid(ref, 2))
            wr16(ref, refnum);
        break;
    }
    case NEW_ALIAS_MINIMAL: {
        // An alias is the FSSpec itself, kept in a handle.
        const uint32_t spec = arg(c, 0), out = arg(c, 1);
        const uint32_t alias = spec && gm_valid(spec, 6 + 256) ? new_handle(6 + 256) : 0;
        if (!alias || !out || !gm_valid(out, 4)) {
            result = MEM_FULL_ERR;
            break;
        }
        memmove(g_mem + rd32(alias), g_mem + spec, 6 + 256);
        wr32(out, alias);
        break;
    }
    case CLOSE_MOVIE_FILE:
        s.files.erase(uint16_t(arg(c, 0)));
        break;
    case NEW_MOVIE_FROM_FILE: {
        // (Movie *, short refNum, short *resId, StringPtr, short flags, Boolean *)
        const uint32_t out = arg(c, 0);
        auto file = s.files.find(uint16_t(arg(c, 1)));
        if (!out || !gm_valid(out, 4) || file == s.files.end()) {
            result = INVALID_MOVIE;
            break;
        }
        const uint32_t movie = new_film(file->second);
        wr32(out, movie);
        if (arg(c, 5) && gm_valid(arg(c, 5), 1))
            wr8(arg(c, 5), 0);
        result = movie ? 0 : MEM_FULL_ERR;
        break;
    }
    case NEW_MOVIE:
        result = new_film("");
        break;
    case NEW_MOVIE_FROM_DATA_REF:
        if (arg(c, 0) && gm_valid(arg(c, 0), 4))
            wr32(arg(c, 0), 0);
        result = COULD_NOT_RESOLVE_DATA_REF;
        break;
    case DISPOSE_MOVIE:
        if (film_of(c, 0)) {
            if (s.films[arg(c, 0)].codec && g_codec)
                g_codec->close(s.films[arg(c, 0)].codec);
            s.films.erase(arg(c, 0));
            heap_free(arg(c, 0));
        }
        break;
    case GET_MOVIE_TIME_SCALE:
        result = film_of(c, 0) ? s.films[arg(c, 0)].time_scale : 0;
        break;
    case GET_MOVIE_DURATION:
        result = film_of(c, 0) ? s.films[arg(c, 0)].duration : 0;
        break;
    case GET_MOVIE_TIME: {
        // (Movie, TimeRecord *) -> TimeValue.
        if (!film_of(c, 0))
            break;
        Film &film = s.films[arg(c, 0)];
        film_check_end(film);
        const uint32_t now = uint32_t(film_time(film));
        const uint32_t record = arg(c, 1);
        if (record && gm_valid(record, 16)) {
            wr32(record, now);
            wr32(record + 4, 0);
            wr32(record + 8, film.time_scale);
            wr32(record + 12, film_of(c, 0));
        }
        result = now;
        break;
    }
    case SET_MOVIE_TIME_VALUE: // (Movie, TimeValue)
        if (film_of(c, 0))
            film_set_time(s.films[arg(c, 0)], int32_t(arg(c, 1)));
        break;
    case SET_MOVIE_TIME: { // (Movie, TimeRecord *)
        const uint32_t record = arg(c, 1);
        if (!film_of(c, 0) || !record || !gm_valid(record, 16))
            break;
        Film &film = s.films[arg(c, 0)];
        const uint32_t scale = rd32(record + 8) ? rd32(record + 8) : film.time_scale;
        film_set_time(film, int64_t(rd32(record)) * film.time_scale / scale);
        break;
    }
    case GO_TO_BEGINNING_OF_MOVIE:
        if (film_of(c, 0))
            film_set_time(s.films[arg(c, 0)], 0);
        break;
    case START_MOVIE:
        if (film_of(c, 0))
            film_set_rate(s.films[arg(c, 0)], 1.0);
        break;
    case STOP_MOVIE:
        if (film_of(c, 0))
            film_set_rate(s.films[arg(c, 0)], 0);
        break;
    case SET_MOVIE_RATE: // (Movie, Fixed)
        if (film_of(c, 0))
            film_set_rate(s.films[arg(c, 0)], int32_t(arg(c, 1)) / 65536.0);
        break;
    case GET_MOVIE_RATE:
        if (film_of(c, 0)) {
            film_check_end(s.films[arg(c, 0)]);
            result = uint32_t(int32_t(std::lround(s.films[arg(c, 0)].rate * 65536.0)));
        }
        break;
    case GET_MOVIE_VOLUME:
        result = film_of(c, 0) ? uint32_t(uint16_t(s.films[arg(c, 0)].volume)) : 0;
        break;
    case SET_MOVIE_VOLUME:
        if (film_of(c, 0)) {
            s.films[arg(c, 0)].volume = int16_t(arg(c, 1));
            film_sound(s.films[arg(c, 0)]);
        }
        break;
    case PREROLL_MOVIE:
        break; // noErr: there is nothing to load ahead
    case UPDATE_MOVIE:
        if (film_of(c, 0))
            film_draw(s.films[arg(c, 0)], true);
        break;
    case SET_IDENTITY_MATRIX:
        if (arg(c, 0) && gm_valid(arg(c, 0), 36)) {
            memset(g_mem + arg(c, 0), 0, 36);
            wr32(arg(c, 0), 0x10000);
            wr32(arg(c, 0) + 16, 0x10000);
            wr32(arg(c, 0) + 32, 0x40000000);
        }
        break;
    case TRANSLATE_MATRIX: // (m, Fixed dx, Fixed dy): the translation row moves
        if (arg(c, 0) && gm_valid(arg(c, 0), 36)) {
            wr32(arg(c, 0) + 24, rd32(arg(c, 0) + 24) + arg(c, 1));
            wr32(arg(c, 0) + 28, rd32(arg(c, 0) + 28) + arg(c, 2));
        }
        break;
    case SCALE_MATRIX: // (m, sx, sy, aboutX, aboutY), for a matrix without rotation
        if (arg(c, 0) && gm_valid(arg(c, 0), 36)) {
            const uint32_t m = arg(c, 0);
            auto fx = [](uint32_t v) { return int32_t(v) / 65536.0; };
            auto to = [](double v) { return uint32_t(int32_t(std::lround(v * 65536.0))); };
            const double sx = fx(arg(c, 1)), sy = fx(arg(c, 2));
            const double ax = fx(arg(c, 3)), ay = fx(arg(c, 4));
            wr32(m, to(fx(rd32(m)) * sx));
            wr32(m + 16, to(fx(rd32(m + 16)) * sy));
            wr32(m + 24, to((fx(rd32(m + 24)) - ax) * sx + ax));
            wr32(m + 28, to((fx(rd32(m + 28)) - ay) * sy + ay));
        }
        break;
    case SET_MOVIE_MATRIX: // (Movie, const MatrixRecord *): its scale and translation
        if (film_of(c, 0) && arg(c, 1) && gm_valid(arg(c, 1), 36)) {
            Film &film = s.films[arg(c, 0)];
            const uint32_t m = arg(c, 1);
            film.sx = int32_t(rd32(m)) / 65536.0;
            film.sy = int32_t(rd32(m + 16)) / 65536.0;
            film.tx = int32_t(rd32(m + 24)) / 65536.0;
            film.ty = int32_t(rd32(m + 28)) / 65536.0;
            film_update_box(film);
        }
        break;
    case GET_MOVIE_SELECTION:
        if (arg(c, 1) && gm_valid(arg(c, 1), 4))
            wr32(arg(c, 1), 0);
        if (arg(c, 2) && gm_valid(arg(c, 2), 4))
            wr32(arg(c, 2), 0);
        break;
    case GET_MOVIE_MATRIX:
        // Scale on the diagonal and the translation, 16.16; 1.0 in 2.30 at w.
        if (arg(c, 1) && gm_valid(arg(c, 1), 36)) {
            Film none;
            const Film &film = film_of(c, 0) ? s.films[arg(c, 0)] : none;
            auto to = [](double v) { return uint32_t(int32_t(std::lround(v * 65536.0))); };
            memset(g_mem + arg(c, 1), 0, 36);
            wr32(arg(c, 1), to(film.sx));
            wr32(arg(c, 1) + 16, to(film.sy));
            wr32(arg(c, 1) + 24, to(film.tx));
            wr32(arg(c, 1) + 28, to(film.ty));
            wr32(arg(c, 1) + 32, 0x40000000);
        }
        break;
    case GET_MOVIE_TRACK_COUNT:
        break; // no tracks: nothing to show or hear
    case IS_MOVIE_DONE:
        result = film_of(c, 0) ? film_done(s.films[arg(c, 0)]) : 1;
        break;
    case GET_MOVIE_BOX:
        if (film_of(c, 0))
            put_rect(arg(c, 1), s.films[arg(c, 0)].box);
        break;
    case SET_MOVIE_BOX:
        // The box sets the matrix: a scale to its size and a move to its corner.
        if (film_of(c, 0) && arg(c, 1) && gm_valid(arg(c, 1), 8)) {
            Film &film = s.films[arg(c, 0)];
            for (int i = 0; i < 4; ++i)
                film.box[i] = int16_t(rd16(arg(c, 1) + 2 * i));
            film.tx = film.box[1];
            film.ty = film.box[0];
            film.sx = film.width ? double(film.box[3] - film.box[1]) / film.width : 1;
            film.sy = film.height ? double(film.box[2] - film.box[0]) / film.height : 1;
            film.drawn = 0;
        }
        break;
    case GET_MOVIE_GWORLD:
        if (film_of(c, 0)) {
            if (arg(c, 1) && gm_valid(arg(c, 1), 4))
                wr32(arg(c, 1), s.films[arg(c, 0)].world);
            if (arg(c, 2) && gm_valid(arg(c, 2), 4))
                wr32(arg(c, 2), s.films[arg(c, 0)].device);
        }
        break;
    case SET_MOVIE_GWORLD:
        if (film_of(c, 0)) {
            s.films[arg(c, 0)].world = arg(c, 1);
            s.films[arg(c, 0)].device = arg(c, 2);
            s.films[arg(c, 0)].drawn = 0;
        }
        break;
    case NEW_MOVIE_CONTROLLER: {
        if (!film_of(c, 0))
            break;
        const uint32_t controller = heap_alloc(16, true);
        if (controller)
            s.controllers[controller] = arg(c, 0);
        result = controller;
        break;
    }
    case CONVERT_TIME_SCALE: {
        // A TimeRecord: a 64-bit value (low word first), its scale, its base.
        const uint32_t record = arg(c, 0), scale = arg(c, 1);
        if (!record || !gm_valid(record, 16) || !scale || !rd32(record + 8))
            break;
        const int64_t value = int64_t(uint64_t(rd32(record)) | uint64_t(rd32(record + 4)) << 32);
        const int64_t converted = value * int64_t(scale) / int64_t(rd32(record + 8));
        wr32(record, uint32_t(uint64_t(converted)));
        wr32(record + 4, uint32_t(uint64_t(converted) >> 32));
        wr32(record + 8, scale);
        break;
    }
    case GET_MOVIE_TIME_BASE:
        result = film_of(c, 0); // the film stands for its own time base
        break;
    case NEW_CALLBACK: {
        if (!film_of(c, 0))
            break;
        const uint32_t cb = heap_alloc(16, true);
        if (cb) {
            State::CallBack call;
            call.movie = arg(c, 0);
            call.type = arg(c, 1) & 0xffff;
            s.callbacks[cb] = call;
        }
        result = cb;
        break;
    }
    case CALL_ME_WHEN: {
        auto it = s.callbacks.find(arg(c, 0));
        if (it == s.callbacks.end()) {
            result = uint32_t(-50); // paramErr
            break;
        }
        it->second.proc = arg(c, 1);
        it->second.ref_con = arg(c, 2);
        it->second.armed = true;
        break;
    }
    case CANCEL_CALLBACK:
        if (s.callbacks.count(arg(c, 0)))
            s.callbacks[arg(c, 0)].armed = false;
        break;
    case DISPOSE_CALLBACK:
        if (s.callbacks.erase(arg(c, 0)))
            heap_free(arg(c, 0));
        break;
    case CALL_COMPONENT: {
        // A movie controller: (instance, {flags, paramSize, what, params}).
        const uint32_t params = arg(c, 1);
        const uint32_t what = params && gm_valid(params, 4) ? rd16(params + 2) : 0;
        LOGV("QuickTime component %08x what %04x (%08x, %08x)", arg(c, 0), what,
             params && gm_valid(params, 8) ? rd32(params + 4) : 0,
             params && gm_valid(params, 12) ? rd32(params + 8) : 0);
        if (!s.controllers.count(arg(c, 0))) {
            result = uint32_t(-2009); // badComponentInstance
            break;
        }
        const uint32_t movie = s.controllers[arg(c, 0)];
        Film &film = s.films[movie];
        // The parameters follow the header in order, a long each.
        const uint32_t size = gm_valid(params, 4) ? rd8(params + 1) : 0;
        auto param = [&](uint32_t i) {
            const uint32_t at = params + 4 + 4 * i;
            return size >= 4 * (i + 1) && gm_valid(at, 4) ? rd32(at) : 0;
        };
        const uint32_t first = gm_valid(params, 8) ? rd32(params + 4) : 0;
        if (what == MC_GET_CURRENT_TIME) {
            // (mc, TimeScale *) -> the film's time.
            if (first && gm_valid(first, 4))
                wr32(first, film.time_scale);
            film_check_end(film);
            result = uint32_t(film_time(film));
            break;
        }
        if (what == MC_GET_CONTROLLER_INFO) {
            // (mc, long *flags)
            film_check_end(film);
            if (first && gm_valid(first, 4))
                wr32(first, (film.rate != 0 ? MC_INFO_IS_PLAYING : 0) |
                                (film.looping ? MC_INFO_IS_LOOPING : 0) |
                                (film.codec ? MC_INFO_HAS_SOUND : 0));
            break;
        }
        if (what == MC_IS_PLAYER_EVENT || what == MC_IDLE) {
            films_task(movie);
            break; // the event is not the controller's: the client handles it
        }
        if (what == MC_DRAW) {
            film_draw(film, true);
            break;
        }
        if (what == MC_SET_CONTROLLER_PORT) {
            // (mc, CGrafPtr): the film draws where its controller does.
            film.world = first;
            film.drawn = 0;
            break;
        }
        if (what == MC_SET_CONTROLLER_BOUNDS_RECT) {
            // (mc, const Rect *): the film and, below it, the attached
            // controller's 16-pixel bar, which Director leaves room for and
            // hides. The film keeps the rest.
            if (first && gm_valid(first, 8)) {
                for (int i = 0; i < 4; ++i)
                    film.box[i] = int16_t(rd16(first + 2 * i));
                if (film.box[2] - film.box[0] > CONTROLLER_BAR)
                    film.box[2] = int16_t(film.box[2] - CONTROLLER_BAR);
                film.drawn = 0;
            }
            break;
        }
        if (what == MC_DO_ACTION) {
            // (mc, short action, void *params): the action is the first.
            const uint32_t action = param(0) & 0xffff, value = param(1);
            switch (action) {
            case MC_ACTION_IDLE:
                films_task(movie);
                break;
            case MC_ACTION_DRAW:
                film_draw(film, true);
                break;
            case MC_ACTION_PLAY:
            case MC_ACTION_PREROLL_AND_PLAY:
                film_set_rate(film, int32_t(value) / 65536.0);
                break;
            case MC_ACTION_GO_TO_TIME:
                if (value && gm_valid(value, 16)) {
                    const uint32_t scale = rd32(value + 8) ? rd32(value + 8) : film.time_scale;
                    film_set_time(film, int64_t(rd32(value)) * film.time_scale / scale);
                }
                break;
            case MC_ACTION_SET_VOLUME:
                film.volume = int16_t(value);
                film_sound(film);
                break;
            case MC_ACTION_GET_VOLUME:
                if (value && gm_valid(value, 2))
                    wr16(value, uint16_t(film.volume));
                break;
            case MC_ACTION_SET_LOOPING:
                film.looping = (value & 0xff) != 0;
                break;
            case MC_ACTION_GET_LOOPING:
                if (value && gm_valid(value, 1))
                    wr8(value, film.looping);
                break;
            case MC_ACTION_GET_PLAY_RATE:
                film_check_end(film);
                if (value && gm_valid(value, 4))
                    wr32(value, uint32_t(int32_t(std::lround(film.rate * 65536.0))));
                break;
            default:
                break;
            }
            LOGV("QuickTime: controller action %u (%08x)", action, value);
            break; // false: the controller leaves the rest to the client
        }
        char key[48];
        snprintf(key, sizeof key, "quicktime:mc:%04x", what);
        log_once(key, "QuickTime: movie controller call %04x answers 0", what);
        break;
    }
    case MOVIES_TASK:
        films_task(film_of(c, 0)); // a null movie is every film
        break;
    default: {
        char key[48];
        snprintf(key, sizeof key, "quicktime:%08x", selector);
        log_once(key, "QuickTime: selector %08x is not modelled, answering 0", selector);
        break;
    }
    }
    set_eax(c, result);
}
// No component is registered, so there is never a component instance to call.
void call_component(X86 *c) {
    log_once("quicktime:component", "QuickTime: a component call, with no components here");
    set_eax(c, uint32_t(-2009)); // badComponentInstance
}
} // namespace

void quicktime_set_film_codec(const QuickTimeFilmCodec *codec) {
    g_codec = codec;
}

void quicktime_set_sound_handler(QuickTimeSoundHandler handler) {
    g_sound_handler = handler;
}

void quicktime_register() {
    static const ImportShim shims[] = {
        {"QuickTime.qts", "theQuickTimeDispatcher", ARGC_CDECL, dispatcher},
        {"QuickTime.qts", "_CallComponent", ARGC_CDECL, call_component},
        {"QuickTime.qts", "_CallComponentFunctionWithStorage", ARGC_CDECL, call_component},
    };
    imports_register(shims, sizeof shims / sizeof shims[0]);
}
