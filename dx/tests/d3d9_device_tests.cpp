// Direct3D 9 device/shader COM contracts through the actual guest ABI.
#include "../dx.h"
#include "../d3d9_pipeline.h"
#include "../d3d9_raster.h"
#include "../host_d9.h"
#include "../d3d9_msl.h"
#include "../d3d9_glsl.h"
#include "../d3d9_wgsl.h"
#include "../../host/gpu/render_scale.h"
#include "../../runtime/memory.h"
#include "../../runtime/win32.h"
#include "guest_abi.h"
#include <algorithm>
#include <array>
#include <vector>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(x)) {                                                                                \
            ++g_failures;                                                                          \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x);                                        \
        }                                                                                          \
    } while (0)
static uint32_t factory;
static bool gpu_capture;
static uint32_t gpu_draws;
static uint32_t shader_announcements;
static bool announced_pixel;
static HostD9Draw captured;
extern "C" int host_d9_active() {
    return gpu_capture ? 1 : 0;
}
extern "C" void host_d9_draw(const HostD9Draw *draw) {
    captured = *draw;
    ++gpu_draws;
}
extern "C" void host_d9_shader_created(const uint8_t *bytes, uint32_t size, uint64_t key,
                                       int pixel) {
    ++shader_announcements;
    announced_pixel = pixel != 0;
    CHECK(bytes && size && d9sh::code_key(bytes, size) == key);
    CHECK(d9sh::program_for_key(key, bytes, size).pixel == announced_pixel);
}
// Frames the device handed to the host (the CPU path's host_present).
struct Shown {
    int w, h;
    uint32_t first;
};
static std::vector<Shown> shown;
extern "C" void host_present(const void *pixels, int w, int h, int bpp, const uint32_t *, int) {
    uint32_t first = 0;
    if (pixels && bpp == 32 && w > 0 && h > 0)
        std::memcpy(&first, pixels, 4);
    shown.push_back({w, h, first});
}
static uint32_t device() {
    const uint32_t p = sc(0);
    std::memset(gm_ptr(p), 0, 56);
    wr32(p, 8);
    wr32(p + 4, 8);
    wr32(p + 8, 21);
    wr32(p + 32, 1);
    CHECK(call_method(factory, 16, {0, 1, 0x1234, 0x20, p, sc(0x100)}) == 0);
    return rd32(sc(0x100));
}
static uint32_t shader(uint32_t dev, bool pixel, uint32_t code) {
    wr32(sc(0x104), 0xdeadbeef);
    const uint32_t hr = call_method(dev, pixel ? 106 : 91, {code, sc(0x104)});
    return hr ? 0 : rd32(sc(0x104));
}
static uint32_t code(bool pixel) {
    const uint32_t words[] = {pixel ? 0xffff0300u : 0xfffe0300u, 0x02000001u,
                              pixel ? 0x800f0800u : 0xe00f0000u, 0xa0e40000u, 0x0000ffffu};
    const uint32_t address = sc(0x1000);
    std::memcpy(gm_ptr(address), words, sizeof words);
    return address;
}
static void shader_contracts() {
    const uint32_t dev = device(), other = device();
    ComObj *owner = com_this(dev);
    CHECK(call_method(dev, 9, {sc(0x200)}) == 0);
    CHECK(rd32(sc(0x200)) == 0 && rd32(sc(0x204)) == 1 && rd32(sc(0x208)) == 0x1234 &&
          rd32(sc(0x20c)) == 0x20);
    CHECK(call_method(dev, 9, {GUEST_SIZE - 8}) != 0);
    CHECK(call_method(dev, 9, {0}) != 0);
    const uint32_t vs = shader(dev, false, code(false)), ps = shader(dev, true, code(true));
    CHECK(vs && ps);
    ComObj *v = com_this(vs), *p = com_this(ps);
    const uint32_t v_id = v->id, p_id = p->id;
    const auto original = *v->d9_shader;
    std::memset(gm_ptr(sc(0x1000)), 0, 20);
    CHECK(call_method(vs, 4, {0, sc(0x300)}) == 0 && rd32(sc(0x300)) == 20);
    wr32(sc(0x300), 19);
    wr32(sc(0x400), 0xdeadbeef);
    CHECK(call_method(vs, 4, {sc(0x400), sc(0x300)}) != 0 && rd32(sc(0x400)) == 0xdeadbeef);
    CHECK(rd32(sc(0x300)) == 20);
    CHECK(call_method(vs, 4, {sc(0x400), sc(0x300)}) == 0);
    CHECK(std::memcmp(gm_ptr(sc(0x400)), original.data(), 20) == 0);
    CHECK(call_method(vs, 4, {0, 0}) != 0);
    wr32(sc(0x300), 20);
    CHECK(call_method(vs, 4, {GUEST_SIZE - 4, sc(0x300)}) != 0);
    const int before = owner->refs;
    CHECK(call_method(vs, 3, {sc(0x300)}) == 0 && rd32(sc(0x300)) == dev &&
          owner->refs == before + 1);
    call_method(dev, 2);
    CHECK(call_method(vs, 3, {GUEST_SIZE - 1}) != 0);
    CHECK(call_method(dev, 92, {vs}) == 0 && v->refs == 2);
    CHECK(call_method(dev, 92, {vs}) == 0 && v->refs == 2);
    CHECK(d9_pipeline(owner->id).vs.bytes == v->d9_shader);
    CHECK(call_method(dev, 107, {ps}) == 0 && p->refs == 2);
    CHECK(call_method(dev, 92, {ps}) != 0 && d9_pipeline(owner->id).vs_object == v_id);
    CHECK(call_method(other, 92, {vs}) != 0);
    CHECK(call_method(dev, 93, {sc(0x300)}) == 0 && rd32(sc(0x300)) == vs && v->refs == 3);
    call_method(vs, 2);
    CHECK(call_method(dev, 108, {sc(0x300)}) == 0 && rd32(sc(0x300)) == ps && p->refs == 3);
    call_method(ps, 2);
    CHECK(call_method(dev, 93, {0}) != 0);
    call_method(vs, 2);
    call_method(ps, 2);
    CHECK(com_get(v_id) && com_get(p_id));
    CHECK(call_method(dev, 92, {0}) == 0 && !com_get(v_id));
    CHECK(call_method(dev, 93, {sc(0x300)}) == 0 && rd32(sc(0x300)) == 0);
    call_method(dev, 2);
    CHECK(!com_get(p_id)); // Device teardown drops the remaining binding.
    call_method(other, 2);
}
static void lifetime() {
    const uint32_t dev = device(), vs = shader(dev, false, code(false));
    const uint32_t dev_id = com_this(dev)->id, vs_id = com_this(vs)->id;
    CHECK(call_method(dev, 92, {vs}) == 0);
    call_method(dev, 2); // The external shader reference retains its device.
    CHECK(com_get(dev_id) && com_get(vs_id));
    CHECK(call_method(vs, 3, {sc(0x300)}) == 0 && rd32(sc(0x300)) == dev);
    call_method(dev, 2);
    call_method(vs, 2); // Dropping it breaks the binding/device cycle.
    CHECK(!com_get(dev_id) && !com_get(vs_id));
}
static void shader_creation_seam() {
    const uint32_t dev = device();
    const uint32_t before = shader_announcements;
    gpu_capture = false;
    uint32_t vs = shader(dev, false, code(false));
    CHECK(vs && shader_announcements == before);
    call_method(vs, 2);
    gpu_capture = true;
    vs = shader(dev, false, code(false));
    CHECK(vs && shader_announcements == before + 1 && !announced_pixel);
    const uint32_t ps = shader(dev, true, code(true));
    CHECK(ps && shader_announcements == before + 2 && announced_pixel);
    CHECK(!shader(dev, false, code(true)) && shader_announcements == before + 2);
    call_method(vs, 2);
    call_method(ps, 2);
    call_method(dev, 2);
    gpu_capture = false;
}
static void invalid_programs() {
    const uint32_t dev = device();
    CHECK(!shader(dev, true, code(false)) && rd32(sc(0x104)) == 0);
    for (uint32_t version : {0u, 0xfffe0400u, 0xfffe0301u, 0xffff0300u}) {
        wr32(sc(0x1000), version);
        wr32(sc(0x1004), 0xffff);
        CHECK(!shader(dev, false, sc(0x1000)) && rd32(sc(0x104)) == 0);
    }
    wr32(GUEST_SIZE - 4, 0xfffe0300);
    CHECK(!shader(dev, false, GUEST_SIZE - 4));
    const uint32_t huge = heap_alloc(1u << 20, true);
    CHECK(huge);
    wr32(huge, 0xfffe0300);
    CHECK(!shader(dev, false, huge)); // Missing END, bounded at one MiB.
    heap_free(huge);
    // END-looking comment data is not the end of the program.
    const uint32_t words[] = {0xfffe0300, 0x0001fffe, 0x0000ffff, 0, 0xffff};
    std::memcpy(gm_ptr(sc(0x1000)), words, sizeof words);
    const uint32_t vs = shader(dev, false, sc(0x1000));
    CHECK(vs);
    CHECK(call_method(vs, 4, {0, sc(0x300)}) == 0 && rd32(sc(0x300)) == sizeof words);
    call_method(vs, 2);
    call_method(dev, 2);
}

static std::vector<uint8_t> words(std::initializer_list<uint32_t> data) {
    std::vector<uint8_t> bytes(data.size() * 4);
    std::memcpy(bytes.data(), data.begin(), bytes.size());
    return bytes;
}
static void shader_features() {
    std::string source, why;
    for (uint32_t index : {0u, 1u}) {
        auto bytes = words({0xffff0300, 0x02000001, 0x800f0800, 0x90e41000u + index, 0xffff});
        const auto &program = d9sh::program_for(bytes);
        CHECK(program.ok);
        CHECK(d9msl::pixel_source(program, {}, &source, &why));
        CHECK(source.find(index ? "[[front_facing]]" : "vin.pos.xy - float2(0.5)") !=
              std::string::npos);
        CHECK(!d9glsl::pixel_source(program, {}, &source, &why) &&
              why.find("miscellaneous") != std::string::npos);
        CHECK(!d9wgsl::pixel_source(program, {}, &source, &why) &&
              why.find("miscellaneous") != std::string::npos);
    }
    for (uint32_t op : {d9sh::OP_DSX, d9sh::OP_DSY}) {
        auto bytes = words({0xffff0200, 0x02000000u | op, 0x800f0000, 0xa0e40000, 0x02000001,
                            0x800f0800, 0x80e40000, 0xffff});
        const auto &program = d9sh::program_for(bytes);
        CHECK(program.ok && program.code[0].op == op);
        CHECK(d9msl::pixel_source(program, {}, &source, &why));
        CHECK(source.find(op == d9sh::OP_DSX ? "dfdx(" : "dfdy(") != std::string::npos);
        CHECK(d9glsl::pixel_source(program, {}, &source, &why));
        CHECK(source.find(op == d9sh::OP_DSX ? "dFdx(" : "dFdy(") != std::string::npos);
        CHECK(d9wgsl::pixel_source(program, {}, &source, &why));
        CHECK(source.find(op == d9sh::OP_DSX ? "dpdx(" : "dpdy(") != std::string::npos);
        auto vertex = program;
        vertex.pixel = false;
        CHECK(!d9msl::vertex_source(vertex, &source, &why));
    }
    // Assembly exponentials are base 2, and vs_1_1 expp splits x into
    // 2^floor(x) and frac(x); later models splat the exponential.
    for (uint32_t version : {0xfffe0101u, 0xfffe0200u}) {
        const uint32_t len = version == 0xfffe0101u ? 0 : 0x02000000u;
        auto bytes = words({version, len | d9sh::OP_EXPP, 0x800f0000, 0xa0e40000, len | 1,
                            0xc00f0000, 0x80e40000, 0xffff});
        const auto &program = d9sh::program_for(bytes);
        CHECK(program.ok && program.code.size() == 2 && program.code[0].op == d9sh::OP_EXPP);
        CHECK(d9wgsl::vertex_source(program, &source, &why));
        CHECK(source.find("exp2(") != std::string::npos);
        CHECK((source.find("exp2(floor(") != std::string::npos) == (len == 0));
        CHECK(source.find(" exp(") == std::string::npos &&
              source.find("(exp(") == std::string::npos);
    }
    // A vs_2_0 relative source names the component of a0 it adds: skinning
    // reads c[a0.x], c[a0.y], c[a0.z] and c[a0.w] for its four bones.
    {
        auto bytes = words({0xfffe0200, 0x03000001, 0xc00f0000, 0xa0e42002, 0xb0550000, 0xffff});
        const auto &program = d9sh::program_for(bytes);
        CHECK(program.ok && program.relative && program.code.size() == 1);
        CHECK(program.code.size() == 1 && program.code[0].src[0].rel &&
              program.code[0].src[0].rel_comp == 1 && !program.code[0].src[0].rel_loop);
        CHECK(d9wgsl::vertex_source(program, &source, &why));
        CHECK(source.find("i32(a0.y)") != std::string::npos);
        CHECK(source.find("i32(a0.x)") == std::string::npos);
    }
    uint32_t base = 0;
    CHECK(!d9gpu::set_render_scale_base(1, base) && base == 0);
    CHECK(!d9gpu::set_render_scale_base(63, base) && base == 0);
    CHECK(d9gpu::set_render_scale_base(64, base) && base == 64);
    CHECK(d9gpu::set_render_scale_base(480, base) && base == 480);
    CHECK(!d9gpu::set_render_scale_base(1, base) && base == 480);
    CHECK(d9gpu::set_render_scale_base(720, base) && base == 720);
}

static uint32_t buffer(uint32_t dev, const void *data, uint32_t bytes, bool index = false) {
    CHECK(call_method(dev, index ? 27 : 26, {bytes, 0, index ? 101u : 0u, 0, sc(0x800), 0}) == 0);
    const uint32_t view = rd32(sc(0x800));
    CHECK(view);
    CHECK(call_method(view, 11, {0, bytes, sc(0x804), 0}) == 0);
    std::memcpy(gm_ptr(rd32(sc(0x804))), data, bytes);
    CHECK(call_method(view, 12) == 0);
    return view;
}
static void instancing(uint32_t stream, uint32_t divisor) {
    const uint32_t dev = device(), color_stream = stream == 7 ? 6 : 7;
    const float vertices[6][4] = {{-1, 1, 0.5f, 1}, {0, 1, 0.5f, 1},  {-1, -1, 0.5f, 1},
                                  {0, 1, 0.5f, 1},  {0, -1, 0.5f, 1}, {-1, -1, 0.5f, 1}};
    const float offsets[2][4] = {{0, 0, 0, 0}, {1, 0, 0, 0}};
    const uint32_t colors[4] = {0xffff0000, divisor == 1 ? 0xff00ff00u : 0xff0000ffu, 0xff00ff00,
                                0xffffff00};
    const uint16_t indices[6] = {0, 1, 2, 3, 4, 5};
    const uint32_t vb = buffer(dev, vertices, sizeof vertices),
                   ib = buffer(dev, indices, sizeof indices, true),
                   offsets_vb = buffer(dev, offsets, sizeof offsets),
                   colors_vb = buffer(dev, colors, sizeof colors);
    const uint8_t decl[32] = {0,
                              0,
                              0,
                              0,
                              3,
                              0,
                              0,
                              0,
                              uint8_t(stream),
                              0,
                              0,
                              0,
                              3,
                              0,
                              5,
                              0,
                              uint8_t(color_stream),
                              0,
                              0,
                              0,
                              4,
                              0,
                              10,
                              0,
                              0xff,
                              0,
                              0,
                              0,
                              17,
                              0,
                              0,
                              0};
    std::memcpy(gm_ptr(sc(0x2000)), decl, sizeof decl);
    CHECK(call_method(dev, 86, {sc(0x2000), sc(0x810)}) == 0);
    const uint32_t declaration = rd32(sc(0x810));
    CHECK(call_method(dev, 87, {declaration}) == 0);
    CHECK(call_method(dev, 100, {0, vb, 0, 16}) == 0);
    CHECK(call_method(dev, 100, {stream, offsets_vb, 0, 16}) == 0);
    CHECK(call_method(dev, 100, {color_stream, colors_vb, 0, 4}) == 0);
    CHECK(call_method(dev, 104, {ib}) == 0);
    const auto vs = words({0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000005,
                           0x900f0001, 0x0200001f, 0x8000000a, 0x900f0002, 0x03000002, 0xc00f0000,
                           0x90e40000, 0x90e40001, 0x02000001, 0xd00f0000, 0x90e40002, 0xffff});
    std::memcpy(gm_ptr(sc(0x1000)), vs.data(), vs.size());
    const uint32_t vertex_shader = shader(dev, false, sc(0x1000));
    const auto ps = words({0xffff0101, 1, 0x800f0000, 0x90e40000, 0xffff});
    std::memcpy(gm_ptr(sc(0x1000)), ps.data(), ps.size());
    const uint32_t pixel_shader = shader(dev, true, sc(0x1000));
    CHECK(call_method(dev, 92, {vertex_shader}) == 0 && call_method(dev, 107, {pixel_shader}) == 0);
    call_method(vertex_shader, 2);
    call_method(pixel_shader, 2);
    CHECK(call_method(dev, 102, {0, HOST_D9_STREAM_INDEXED | 2u * divisor}) == 0);
    CHECK(call_method(dev, 102, {stream, HOST_D9_STREAM_INSTANCE | divisor}) == 0);
    CHECK(call_method(dev, 102, {color_stream, HOST_D9_STREAM_INSTANCE | 1}) == 0);
    CHECK(call_method(dev, 103, {stream, sc(0x820)}) == 0 &&
          rd32(sc(0x820)) == (HOST_D9_STREAM_INSTANCE | divisor));
    CHECK(call_method(dev, 103, {8, sc(0x820)}) != 0 && call_method(dev, 103, {0, 0}) != 0);
    for (auto invalid : {std::array<uint32_t, 2>{8, 1},
                         {0, 0},
                         {0, HOST_D9_STREAM_INSTANCE | 1},
                         {1, HOST_D9_STREAM_INDEXED | 1},
                         {1, 0xc0000001u}})
        CHECK(call_method(dev, 102, {invalid[0], invalid[1]}) != 0);
    auto &pipeline = d9_pipeline(com_this(dev)->id);
    pipeline.rs[7] = 0;
    pipeline.rs[22] = 1;
    pipeline.rs_set[22] = true;
    CHECK(call_method(dev, 43, {0, 0, 1, 0xff000000, 0x3f800000, 0}) == 0);
    CHECK(call_method(dev, 82, {4, 0, 0, 6, 0, 2}) == 0);
    CHECK(call_method(dev, 18, {0, 0, 0, sc(0x830)}) == 0);
    const uint32_t target = rd32(sc(0x830));
    D9SurfaceInfo surface;
    CHECK(d9_surface_info(com_this(target)->id, &surface));
    uint32_t left = 0, right = 0;
    std::memcpy(&left, surface.data + 2 * surface.pitch + 1 * 4, 4);
    std::memcpy(&right, surface.data + 2 * surface.pitch + 6 * 4, 4);
    CHECK((left & 0xffffff) == (divisor == 1 ? 0xff0000u : 0x0000ffu));
    CHECK((right & 0xffffff) == (divisor == 1 ? 0x00ff00u : 0xffff00u));
    const uint32_t before = gpu_draws;
    gpu_capture = true;
    CHECK(call_method(dev, 82, {4, 0, 0, 6, 0, 2}) == 0);
    gpu_capture = false;
    CHECK(gpu_draws == before + 1 && captured.instance_count == 2 * divisor);
    CHECK(captured.stream[stream].frequency == (HOST_D9_STREAM_INSTANCE | divisor));
    CHECK(captured.stream[color_stream].frequency == (HOST_D9_STREAM_INSTANCE | 1));
    CHECK(call_method(dev, 43, {0, 0, 1, 0xff000000, 0x3f800000, 0}) == 0);
    CHECK(call_method(dev, 100, {0, vb, 0, 0xffffffffu}) == 0);
    CHECK(call_method(dev, 82, {4, 0x7fffffffu, 0, 6, 0, 2}) == 0);
    std::memcpy(&left, surface.data + 2 * surface.pitch + 1 * 4, 4);
    CHECK((left & 0xffffff) == 0); // Overflowing vertex offsets cannot escape a buffer.
    for (uint32_t view : {target, dev, declaration, vb, ib, offsets_vb, colors_vb})
        call_method(view, 2);
}
// CreateDevice masks every FPU exception unless D3DCREATE_FPU_PRESERVE (2) is
// passed, and leaves precision control as the guest set it.
static void fpu_reset() {
    const uint32_t p = sc(0);
    std::memset(gm_ptr(p), 0, 56);
    wr32(p, 8);
    wr32(p + 4, 8);
    wr32(p + 8, 21);
    wr32(p + 32, 1);
    for (uint32_t behavior : {0x40u, 0x42u}) {
        g_cpu.fpu_cw = 0x0360; // exceptions unmasked, 64-bit precision
        CHECK(call_method(factory, 16, {0, 1, 0x1234, behavior, p, sc(0x100)}) == 0);
        CHECK(g_cpu.fpu_cw == (behavior & 2 ? 0x0360 : 0x037f));
        call_method(rd32(sc(0x100)), 2);
    }
    g_cpu.fpu_cw = 0x037f;
}

// The getters read back what the setters recorded; a draw above
// MaxPrimitiveCount is refused before any size arithmetic.
static void getters_and_limits() {
    const uint32_t dev = device();
    CHECK(call_method(dev, 57, {27, 1}) == 0);
    wr32(sc(0x300), 0xdeadbeef);
    CHECK(call_method(dev, 58, {27, sc(0x300)}) == 0 && rd32(sc(0x300)) == 1);
    CHECK(call_method(dev, 69, {1, 5, 2}) == 0);
    CHECK(call_method(dev, 68, {1, 5, sc(0x300)}) == 0 && rd32(sc(0x300)) == 2);
    CHECK(call_method(dev, 67, {0, 1, 2}) == 0);
    CHECK(call_method(dev, 66, {0, 1, sc(0x300)}) == 0 && rd32(sc(0x300)) == 2);
    CHECK(call_method(dev, 64, {0, sc(0x300)}) == 0 && rd32(sc(0x300)) == 0);
    CHECK(call_method(dev, 83, {4, 0x80000001u, sc(0x400), 16}) == 0x8876086cu);
    CHECK(call_method(dev, 81, {4, 0, 1048576}) == 0x8876086cu);
    call_method(dev, 2);
}

// A texture level holds one texture reference while the game holds the level,
// and goes with the texture; bound targets are held by the device.
static void resource_lifetime() {
    const uint32_t dev = device();
    CHECK(call_method(dev, 23, {4, 4, 1, 1, 21, 0, sc(0x500), 0}) == 0);
    const uint32_t tex = rd32(sc(0x500));
    ComObj *t = com_this(tex);
    const uint32_t tex_id = t->id, level_id = t->surfaces.at(0);
    CHECK(call_method(tex, 18, {0, sc(0x504)}) == 0);
    CHECK(call_method(tex, 18, {0, sc(0x508)}) == 0);
    const uint32_t level = rd32(sc(0x504));
    CHECK(level && level == rd32(sc(0x508)) && t->refs == 2);
    call_method(level, 2);
    CHECK(t->refs == 2);
    // Bound as a render target, the level keeps its texture after the game's
    // own references are gone.
    CHECK(call_method(dev, 37, {0, level}) == 0);
    call_method(level, 2);
    call_method(tex, 2);
    CHECK(com_get(tex_id) && com_get(level_id));
    CHECK(call_method(dev, 38, {0, sc(0x50c)}) == 0 && rd32(sc(0x50c)) == level);
    call_method(level, 2);
    CHECK(call_method(dev, 18, {0, 0, 0, sc(0x510)}) == 0);
    const uint32_t back = rd32(sc(0x510));
    CHECK(call_method(dev, 37, {0, back}) == 0);
    CHECK(!com_get(tex_id) && !com_get(level_id)); // the texture took its level with it
    call_method(back, 2);

    // Depth: SetDepthStencilSurface holds the surface; with none bound the
    // getter answers D3DERR_NOTFOUND.
    CHECK(call_method(dev, 29, {8, 8, 75, 0, 0, 0, sc(0x520), 0}) == 0);
    const uint32_t z = rd32(sc(0x520));
    const uint32_t z_id = com_this(z)->id;
    CHECK(call_method(dev, 39, {z}) == 0);
    call_method(z, 2);
    CHECK(com_get(z_id));
    CHECK(call_method(dev, 40, {sc(0x524)}) == 0 && rd32(sc(0x524)) == z);
    call_method(z, 2);
    CHECK(call_method(dev, 39, {0}) == 0 && !com_get(z_id));
    CHECK(call_method(dev, 40, {sc(0x524)}) == 0x88760866u && rd32(sc(0x524)) == 0);
    call_method(dev, 2);
}

// A dynamic buffer keeps its guest copy between locks (nothing copied in),
// writes back only what changed inside the locked ranges, and drops nothing a
// static buffer would keep.
static void buffer_staging() {
    const uint32_t dev = device();
    CHECK(call_method(dev, 26, {64, 0x200, 0, 0, sc(0x800), 0}) == 0);
    const uint32_t vb = rd32(sc(0x800));
    ComObj *o = com_this(vb);
    CHECK(call_method(vb, 11, {0, 0, sc(0x804), 0}) == 0);
    const uint32_t first = rd32(sc(0x804));
    std::memset(gm_ptr(first), 0x11, 64);
    CHECK(call_method(vb, 12) == 0);
    CHECK(o->stage == first && o->blob[63] == 0x11);
    // Nested ranged locks: the union is written back; a byte outside it is not.
    CHECK(call_method(vb, 11, {8, 8, sc(0x804), 0}) == 0 && rd32(sc(0x804)) == first + 8);
    CHECK(call_method(vb, 11, {40, 8, sc(0x808), 0}) == 0 && rd32(sc(0x808)) == first + 40);
    gm_ptr(first)[8] = 0x22;
    gm_ptr(first)[47] = 0x33;
    gm_ptr(first)[0] = 0x44; // outside every locked range: undefined, not kept
    CHECK(call_method(vb, 12) == 0 && o->blob[8] == 0x11);
    CHECK(call_method(vb, 12) == 0);
    CHECK(o->blob[8] == 0x22 && o->blob[47] == 0x33 && o->blob[0] == 0x11);
    // Released while locked.
    CHECK(call_method(vb, 11, {0, 0, sc(0x804), 0}) == 0);
    call_method(vb, 2);
    // A static buffer drops its copy at the last Unlock.
    CHECK(call_method(dev, 26, {64, 0, 0, 0, sc(0x800), 0}) == 0);
    const uint32_t still = rd32(sc(0x800));
    CHECK(call_method(still, 11, {0, 0, sc(0x804), 0}) == 0);
    std::memset(gm_ptr(rd32(sc(0x804))), 0x55, 64);
    CHECK(call_method(still, 12) == 0);
    CHECK(com_this(still)->stage == 0 && com_this(still)->blob[0] == 0x55);
    call_method(still, 2);
    call_method(dev, 2);
}

// SetFVF binds a declaration, and a draw with no shaders bound is drawn with
// generated fixed-function programs that every shader backend accepts.
static void fixed_function() {
    const uint32_t dev = device();
    CHECK(call_method(dev, 89, {0x144}) == 0);
    CHECK(call_method(dev, 90, {sc(0x300)}) == 0 && rd32(sc(0x300)) == 0x144);
    CHECK(d9_pipeline(com_this(dev)->id).declaration != 0);
    CHECK(call_method(dev, 89, {0x100}) != 0); // no position
    CHECK(call_method(dev, 89, {0x44}) == 0);  // XYZRHW | DIFFUSE
    const float quad[3][5] = {{0, 0, 0.5f, 1, 0}, {8, 0, 0.5f, 1, 0}, {0, 8, 0.5f, 1, 0}};
    std::memcpy(gm_ptr(sc(0x600)), quad, sizeof quad);
    for (int i = 0; i < 3; ++i)
        wr32(sc(0x600) + 20 * i + 16, 0xff00ff00u);
    const uint32_t before = gpu_draws, announced = shader_announcements;
    gpu_capture = true;
    CHECK(call_method(dev, 83, {4, 1, sc(0x600), 20}) == 0);
    gpu_capture = false;
    CHECK(gpu_draws == before + 1 && shader_announcements == announced + 2);
    CHECK(captured.vs && captured.ps && captured.vconst_count && captured.pconst_count);
    std::string source, why;
    const auto &vs = d9sh::program_for_key(captured.vs_key, captured.vs, captured.vs_size);
    const auto &ps = d9sh::program_for_key(captured.ps_key, captured.ps, captured.ps_size);
    CHECK(vs.ok && !vs.pixel && ps.ok && ps.pixel);
    CHECK(d9wgsl::vertex_source(vs, &source, &why));
    CHECK(d9wgsl::pixel_source(ps, {}, &source, &why));
    CHECK(d9msl::vertex_source(vs, &source, &why));
    CHECK(d9glsl::vertex_source(vs, &source, &why));
    call_method(dev, 2);
}

// IDirect3DSwapChain9 slots, and the device slots that reach a swap chain.
enum : uint32_t {
    SC_QueryInterface = 0,
    SC_AddRef = 1,
    SC_Release = 2,
    SC_Present = 3,
    SC_GetFrontBufferData = 4,
    SC_GetBackBuffer = 5,
    SC_GetRasterStatus = 6,
    SC_GetDisplayMode = 7,
    SC_GetDevice = 8,
    SC_GetPresentParameters = 9,
    DEV_GetDisplayMode = 8,
    DEV_CreateAdditionalSwapChain = 13,
    DEV_GetSwapChain = 14,
    DEV_GetNumberOfSwapChains = 15,
    DEV_Reset = 16,
    DEV_Present = 17,
    DEV_GetBackBuffer = 18,
    DEV_GetRasterStatus = 19,
    DEV_GetFrontBufferData = 33,
    DEV_CreateOffscreenPlainSurface = 36,
    DEV_Clear = 43,
};
static constexpr uint32_t INVALIDCALL = 0x8876086cu;
static uint32_t swap_chain(uint32_t dev, uint32_t index = 0, uint32_t *hr = nullptr) {
    wr32(sc(0x2000), 0xdeadbeef);
    const uint32_t r = call_method(dev, DEV_GetSwapChain, {index, sc(0x2000)});
    if (hr)
        *hr = r;
    return rd32(sc(0x2000));
}
static uint32_t present_params(uint32_t w, uint32_t h, uint32_t windowed) {
    const uint32_t p = sc(0x2100);
    std::memset(gm_ptr(p), 0, 56);
    wr32(p, w);
    wr32(p + 4, h);
    wr32(p + 8, 21);
    wr32(p + 32, windowed);
    return p;
}
// A renderer may present only through the implicit swap chain it got from
// GetSwapChain(0), never through the device; GetSwapChain used to answer
// D3D_OK and leave the pointer unwritten.
static void swap_chain_contracts() {
    const uint32_t dev = device();
    ComObj *owner = com_this(dev);
    const uint32_t dev_id = owner->id;
    CHECK(call_method(dev, DEV_GetNumberOfSwapChains) == 1);
    uint32_t hr = 0;
    // Only index 0 exists; anything else is refused with a null pointer.
    CHECK(swap_chain(dev, 1, &hr) == 0 && hr == INVALIDCALL);
    CHECK(call_method(dev, DEV_GetSwapChain, {0, 0}) == INVALIDCALL);
    CHECK(call_method(dev, DEV_GetSwapChain, {0, GUEST_SIZE - 2}) == INVALIDCALL);
    const int base = owner->refs;
    const uint32_t chain = swap_chain(dev, 0, &hr);
    CHECK(hr == 0 && chain && chain != 0xdeadbeef);
    ComObj *object = com_this(chain);
    CHECK(object && object != owner);
    if (!object)
        return;
    const uint32_t chain_id = object->id;
    // The game's reference retains the device, as Direct3D's children do.
    CHECK(owner->refs == base + 1);
    // One implicit chain: asking again returns the same object, referenced again.
    CHECK(swap_chain(dev) == chain && owner->refs == base + 1);
    // References: the device's own and the game's two.
    CHECK(call_method(chain, SC_Release) == 2);
    CHECK(call_method(chain, SC_AddRef) == 3);
    CHECK(call_method(chain, SC_Release) == 2);
    // QueryInterface: IDirect3DSwapChain9 and IUnknown are this object.
    static const uint8_t iid_chain[16] = {0xf2, 0x50, 0x49, 0x79, 0xfc, 0xad, 0x8a, 0x45,
                                          0x90, 0x5e, 0x10, 0xa1, 0x0b, 0x0b, 0x50, 0x3b};
    static const uint8_t iid_unknown[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
    std::memcpy(gm_ptr(sc(0x2200)), iid_chain, 16);
    std::memcpy(gm_ptr(sc(0x2210)), iid_unknown, 16);
    CHECK(call_method(chain, SC_QueryInterface, {sc(0x2200), sc(0x2220)}) == 0 &&
          com_this(rd32(sc(0x2220))) == object);
    call_method(rd32(sc(0x2220)), SC_Release);
    CHECK(call_method(chain, SC_QueryInterface, {sc(0x2210), sc(0x2220)}) == 0 &&
          com_this(rd32(sc(0x2220))) == object);
    call_method(rd32(sc(0x2220)), SC_Release);
    // GetDevice
    CHECK(call_method(chain, SC_GetDevice, {sc(0x2230)}) == 0 && rd32(sc(0x2230)) == dev);
    call_method(dev, 2);
    CHECK(call_method(chain, SC_GetDevice, {0}) == INVALIDCALL);
    // GetPresentParameters: what CreateDevice was given, with the defaults the
    // runtime fills in (back buffer count 1, the focus window as device window).
    std::memset(gm_ptr(sc(0x2300)), 0xcc, 56);
    CHECK(call_method(chain, SC_GetPresentParameters, {sc(0x2300)}) == 0);
    CHECK(rd32(sc(0x2300)) == 8 && rd32(sc(0x2304)) == 8 && rd32(sc(0x2308)) == 21 &&
          rd32(sc(0x230c)) == 1 && rd32(sc(0x231c)) == 0x1234 && rd32(sc(0x2320)) == 1 &&
          rd32(sc(0x2324)) == 0 && rd32(sc(0x2334)) == 0);
    CHECK(call_method(chain, SC_GetPresentParameters, {0}) == INVALIDCALL);
    // GetBackBuffer: the device's back buffer, referenced.
    CHECK(call_method(dev, DEV_GetBackBuffer, {0, 0, 0, sc(0x2400)}) == 0);
    const uint32_t bb = rd32(sc(0x2400));
    CHECK(bb && call_method(chain, SC_GetBackBuffer, {0, 0, sc(0x2404)}) == 0 &&
          rd32(sc(0x2404)) == bb);
    // The device's own references (the back buffer, the bound target) and two of ours.
    CHECK(com_this(bb) && com_this(bb)->refs == 4);
    CHECK(call_method(bb, 2) == 3);
    CHECK(call_method(bb, 2) == 2);
    wr32(sc(0x2404), 0xdeadbeef);
    CHECK(call_method(chain, SC_GetBackBuffer, {0, 0, 0}) == INVALIDCALL);
    // The device's GetBackBuffer names a swap chain too; only chain 0 exists.
    CHECK(call_method(dev, DEV_GetBackBuffer, {1, 0, 0, sc(0x2404)}) == INVALIDCALL &&
          rd32(sc(0x2404)) == 0);
    // Present through the chain is the device's Present: one frame to the host.
    CHECK(call_method(dev, DEV_Clear, {0, 0, 1, 0x00336699, 0x3f800000, 0}) == 0);
    shown.clear();
    CHECK(call_method(chain, SC_Present, {0, 0, 0, 0, 0}) == 0);
    CHECK(shown.size() == 1 && shown[0].w == 8 && shown[0].h == 8 &&
          (shown[0].first & 0xffffff) == 0x336699);
    CHECK(call_method(dev, DEV_Present, {0, 0, 0, 0}) == 0 && shown.size() == 2);
    // GetDisplayMode: windowed, the adapter's mode, as the factory reports it.
    CHECK(call_method(factory, 8, {0, sc(0x2500)}) == 0);
    CHECK(call_method(chain, SC_GetDisplayMode, {sc(0x2510)}) == 0 &&
          !std::memcmp(gm_ptr(sc(0x2500)), gm_ptr(sc(0x2510)), 16));
    CHECK(call_method(dev, DEV_GetDisplayMode, {0, sc(0x2520)}) == 0 &&
          !std::memcmp(gm_ptr(sc(0x2500)), gm_ptr(sc(0x2520)), 16));
    std::memset(gm_ptr(sc(0x2520)), 0xcc, 16);
    CHECK(call_method(dev, DEV_GetDisplayMode, {1, sc(0x2520)}) == INVALIDCALL);
    CHECK(call_method(chain, SC_GetDisplayMode, {0}) == INVALIDCALL);
    // GetRasterStatus: in the vertical blank (scan line 0) or on a visible line.
    const uint32_t mode_h = rd32(sc(0x2504));
    for (int i = 0; i < 2; ++i) {
        std::memset(gm_ptr(sc(0x2600)), 0xcc, 8);
        const uint32_t r = i ? call_method(dev, DEV_GetRasterStatus, {0, sc(0x2600)})
                             : call_method(chain, SC_GetRasterStatus, {sc(0x2600)});
        CHECK(r == 0);
        const uint32_t vblank = rd32(sc(0x2600)), line = rd32(sc(0x2604));
        CHECK((vblank == 1 && line == 0) || (vblank == 0 && line < mode_h));
    }
    CHECK(call_method(dev, DEV_GetRasterStatus, {1, sc(0x2600)}) == INVALIDCALL);
    CHECK(call_method(chain, SC_GetRasterStatus, {0}) == INVALIDCALL);
    // GetFrontBufferData: the presented picture into an A8R8G8B8 surface.
    CHECK(call_method(dev, DEV_CreateOffscreenPlainSurface, {8, 8, 21, 2, sc(0x2700), 0}) == 0);
    const uint32_t front = rd32(sc(0x2700));
    CHECK(call_method(dev, DEV_CreateOffscreenPlainSurface, {8, 8, 22, 2, sc(0x2704), 0}) == 0);
    const uint32_t wrong = rd32(sc(0x2704));
    CHECK(call_method(chain, SC_GetFrontBufferData, {front}) == 0);
    CHECK(call_method(front, 13, {sc(0x2710), 0, 0}) == 0);
    const uint32_t bits = rd32(sc(0x2714)), pitch = rd32(sc(0x2710));
    CHECK(bits && rd32(bits) == 0xff336699u && rd32(bits + 7 * pitch + 28) == 0xff336699u);
    call_method(front, 14);
    CHECK(call_method(chain, SC_GetFrontBufferData, {wrong}) == INVALIDCALL);
    CHECK(call_method(chain, SC_GetFrontBufferData, {0}) == INVALIDCALL);
    CHECK(call_method(dev, DEV_GetFrontBufferData, {0, front}) == 0);
    CHECK(call_method(dev, DEV_GetFrontBufferData, {1, front}) == INVALIDCALL);
    call_method(front, 2);
    call_method(wrong, 2);
    // Reset keeps the chain valid and its present parameters current.
    CHECK(call_method(dev, DEV_Reset, {present_params(16, 4, 1)}) == 0);
    CHECK(com_get(chain_id) == object && swap_chain(dev) == chain);
    call_method(chain, SC_Release);
    CHECK(call_method(chain, SC_GetPresentParameters, {sc(0x2300)}) == 0 &&
          rd32(sc(0x2300)) == 16 && rd32(sc(0x2304)) == 4);
    shown.clear();
    CHECK(call_method(chain, SC_Present, {0, 0, 0, 0, 0}) == 0 && shown.size() == 1 &&
          shown[0].w == 16 && shown[0].h == 4);
    // Full screen: the display mode is the back buffer's, at the asked refresh rate.
    wr32(present_params(32, 16, 0) + 48, 75);
    CHECK(call_method(dev, DEV_Reset, {sc(0x2100)}) == 0);
    CHECK(call_method(chain, SC_GetDisplayMode, {sc(0x2510)}) == 0 && rd32(sc(0x2510)) == 32 &&
          rd32(sc(0x2514)) == 16 && rd32(sc(0x2518)) == 75 && rd32(sc(0x251c)) == 22);
    CHECK(call_method(chain, SC_GetRasterStatus, {sc(0x2600)}) == 0 &&
          (rd32(sc(0x2600)) ? rd32(sc(0x2604)) == 0 : rd32(sc(0x2604)) < 16));
    // A refresh rate past a nanosecond a frame must not divide by zero.
    wr32(present_params(32, 16, 0) + 48, 0xffffffffu);
    CHECK(call_method(dev, DEV_Reset, {sc(0x2100)}) == 0);
    CHECK(call_method(chain, SC_GetRasterStatus, {sc(0x2600)}) == 0);
    // No additional swap chains: refused with a null pointer.
    wr32(sc(0x2800), 0xdeadbeef);
    CHECK(call_method(dev, DEV_CreateAdditionalSwapChain, {present_params(8, 8, 1), sc(0x2800)}) ==
              INVALIDCALL &&
          rd32(sc(0x2800)) == 0);
    // The chain outlives the game's device reference, and takes the device with it.
    CHECK(call_method(dev, 2) == 1); // the chain's hold remains
    CHECK(com_get(dev_id) && com_get(chain_id));
    CHECK(call_method(chain, SC_GetDevice, {sc(0x2230)}) == 0 && rd32(sc(0x2230)) == dev);
    call_method(dev, 2);
    CHECK(call_method(chain, SC_Release) == 0);
    CHECK(!com_get(dev_id) && !com_get(chain_id));
    // Without a game reference the device owns the chain and ends it.
    const uint32_t other = device();
    const uint32_t other_id = com_this(other)->id;
    const uint32_t chain2 = swap_chain(other);
    const uint32_t chain2_id = com_this(chain2)->id;
    CHECK(call_method(chain2, SC_Release) == 1);
    CHECK(call_method(other, 2) == 0);
    CHECK(!com_get(other_id) && !com_get(chain2_id));
    // A device over-released while the game holds its chain: the chain is
    // detached and refuses from then on, and its last release is clean.
    const uint32_t third = device();
    const uint32_t chain3 = swap_chain(third);
    CHECK(call_method(third, 2) == 1);
    CHECK(call_method(third, 2) == 0);
    CHECK(com_this(chain3) && call_method(chain3, SC_Present, {0, 0, 0, 0, 0}) == INVALIDCALL);
    CHECK(call_method(chain3, SC_GetDevice, {sc(0x2230)}) == INVALIDCALL);
    CHECK(call_method(chain3, SC_Release) == 0);
    // A chain torn down directly lets go of the device it was holding.
    const uint32_t fourth = device();
    const uint32_t fourth_id = com_this(fourth)->id;
    const uint32_t chain4 = swap_chain(fourth);
    com_destroy(com_this(chain4));
    CHECK(com_this(fourth) && com_this(fourth)->refs == 1);
    CHECK(call_method(fourth, 2) == 0 && !com_get(fourth_id));
}

// A device slot the kit does not implement logs once and refuses: every
// out-pointer it names is nulled (an interface) or zeroed (a value), so a
// caller that ignores the error does not read garbage.
struct Refused {
    uint32_t slot;
    std::vector<uint32_t> args; // OUT marks an out-pointer, filled with 0xcc
    uint32_t out_bytes;         // bytes each out-pointer names
};
static constexpr uint32_t OUT = 0xfffffff0u, PARAMS = 0xfffffff1u;
static void unimplemented_slots_refuse() {
    const uint32_t dev = device();
    const std::vector<Refused> refused = {
        {13, {PARAMS, OUT}, 4}, // CreateAdditionalSwapChain(pPP, ppSwapChain)
        {22, {0, OUT}, 1536},   // GetGammaRamp(iSwapChain, pRamp)
        // CreateVolumeTexture(W, H, D, Levels, Usage, Format, Pool, ppVolumeTexture, pShared)
        {24, {4, 4, 4, 1, 0, 21, 1, OUT, 0}, 4},
        {45, {2, OUT}, 64},           // GetTransform(state, pMatrix)
        {56, {0, OUT}, 16},           // GetClipPlane(index, pPlane)
        {59, {1, OUT}, 4},            // CreateStateBlock(type, ppSB)
        {61, {OUT}, 4},               // EndStateBlock(ppSB)
        {63, {OUT}, 8},               // GetClipStatus(pClipStatus)
        {72, {0, OUT}, 1024},         // GetPaletteEntries(palette, pEntries)
        {74, {OUT}, 4},               // GetCurrentTexturePalette(pPaletteNumber)
        {76, {OUT}, 16},              // GetScissorRect(pRect)
        {88, {OUT}, 4},               // GetVertexDeclaration(ppDecl)
        {95, {0, OUT, 2}, 32},        // GetVertexShaderConstantF(start, pData, 2 vectors)
        {97, {0, OUT, 2}, 32},        // GetVertexShaderConstantI(start, pData, 2 vectors)
        {99, {0, OUT, 3}, 12},        // GetVertexShaderConstantB(start, pData, 3 bools)
        {101, {0, OUT, OUT, OUT}, 4}, // GetStreamSource(stream, ppData, pOffset, pStride)
        {105, {OUT}, 4},              // GetIndices(ppIndexData)
        {110, {0, OUT, 2}, 32},       // GetPixelShaderConstantF
        {112, {0, OUT, 2}, 32},       // GetPixelShaderConstantI
        {114, {0, OUT, 3}, 12},       // GetPixelShaderConstantB
    };
    for (const Refused &r : refused) {
        std::vector<uint32_t> outs;
        std::vector<uint32_t> args;
        uint32_t at = sc(0x2000);
        for (uint32_t a : r.args) {
            if (a == PARAMS) {
                args.push_back(present_params(8, 8, 1));
                continue;
            }
            if (a != OUT) {
                args.push_back(a);
                continue;
            }
            std::memset(gm_ptr(at), 0xcc, r.out_bytes + 4);
            outs.push_back(at);
            args.push_back(at);
            at += (r.out_bytes + 4 + 15) & ~15u;
        }
        uint32_t hr = 0;
        switch (args.size()) {
        case 1:
            hr = call_method(dev, r.slot, {args[0]});
            break;
        case 2:
            hr = call_method(dev, r.slot, {args[0], args[1]});
            break;
        case 3:
            hr = call_method(dev, r.slot, {args[0], args[1], args[2]});
            break;
        case 4:
            hr = call_method(dev, r.slot, {args[0], args[1], args[2], args[3]});
            break;
        case 9:
            hr = call_method(
                dev, r.slot,
                {args[0], args[1], args[2], args[3], args[4], args[5], args[6], args[7], args[8]});
            break;
        }
        if (hr != INVALIDCALL)
            std::fprintf(stderr, "slot %u returned %08x\n", r.slot, hr);
        CHECK(hr == INVALIDCALL);
        for (uint32_t out : outs) {
            bool zero = true;
            for (uint32_t i = 0; i < r.out_bytes; ++i)
                zero = zero && gm_ptr(out)[i] == 0;
            if (!zero)
                std::fprintf(stderr, "slot %u left its out-pointer unwritten\n", r.slot);
            CHECK(zero);
            CHECK(gm_ptr(out)[r.out_bytes] == 0xcc); // and nothing past it
        }
        // A null or unmapped out-pointer is refused without a write.
        if (args.size() <= 4) {
            std::vector<uint32_t> bad = args;
            for (uint32_t &a : bad)
                if (std::find(outs.begin(), outs.end(), a) != outs.end())
                    a = GUEST_SIZE - 2;
            uint32_t h2 = 0;
            switch (bad.size()) {
            case 1:
                h2 = call_method(dev, r.slot, {bad[0]});
                break;
            case 2:
                h2 = call_method(dev, r.slot, {bad[0], bad[1]});
                break;
            case 3:
                h2 = call_method(dev, r.slot, {bad[0], bad[1], bad[2]});
                break;
            case 4:
                h2 = call_method(dev, r.slot, {bad[0], bad[1], bad[2], bad[3]});
                break;
            }
            CHECK(h2 == INVALIDCALL);
        }
    }
    // ValidateDevice is a capability probe: every state renders in one pass.
    wr32(sc(0x2000), 0xdeadbeef);
    CHECK(call_method(dev, 70, {sc(0x2000)}) == 0 && rd32(sc(0x2000)) == 1);
    CHECK(call_method(dev, 70, {0}) == INVALIDCALL);
    // No out-pointer: BeginStateBlock keeps the plain stub's D3D_OK.
    CHECK(call_method(dev, 60) == 0);
    call_method(dev, 2);
}
int main() {
    mem_init();
    imports_init();
    dx_register_shims();
    win32_init(".");
    g_stack_top = STACK_TOP - 0x1000;
    g_scratch = heap_alloc(0x4000, true);
    cpu_reset();
    factory = call_shim(tramp("d3d9.dll", "Direct3DCreate9"), {32});
    shader_contracts();
    shader_creation_seam();
    lifetime();
    invalid_programs();
    shader_features();
    fpu_reset();
    getters_and_limits();
    resource_lifetime();
    buffer_staging();
    fixed_function();
    for (uint32_t stream = 1; stream < 8; ++stream)
        for (uint32_t divisor : {1u, 2u})
            instancing(stream, divisor);
    swap_chain_contracts();
    unimplemented_slots_refuse();
    call_method(factory, 2);
    std::printf("D3D9 device: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
