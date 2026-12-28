#include "../mods/pop_mod_api.h"
#include "passes.h"
// d3d.cpp - Direct3D 2/3: the Direct3D object, the device, viewports,
// materials, lights and textures.
//
// This is a recorder, not a rasterizer. Every draw is forwarded to
// host_d3d_draw with the vertex data, the render-state snapshot, the active
// transforms and the texture handle; Task 7's Metal renderer turns that
// command list into pixels. Nothing here rasterizes into a surface, so a
// headless run produces no image and no error.
//
// The game reaches Direct3D through QueryInterface(IID_IDirect3D2) on its
// DirectDraw object, then IDirect3D2::FindDevice for IID_IDirect3DHALDevice
// and CreateDevice on the back buffer. All three are implemented for real:
// static cross-referencing of the EXE shows IID_IDirect3D2 and
// IID_IDirect3DHALDevice are both referenced from code, so this build of the
// game does render through Direct3D rather than a software path.
#include "com.h"
#include "dx.h"
#include "game_config.h"
#include "host_api.h"
#include "ddraw.h"
#include "../runtime/memory.h"
#include "../platform/os.h"
#include "../runtime/mods_seam.h"
#include "../mods/sprite_view.h"

#include <stdlib.h>
#include <string.h>
#include <vector>
#include <map>
#include <unordered_map>
#include <iterator>
#include <algorithm>
#include <cmath>
#include <array>

#define IID_BYTES(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7)                                         \
    {(uint8_t)((a) & 0xff),                                                                        \
     (uint8_t)(((a) >> 8) & 0xff),                                                                 \
     (uint8_t)(((a) >> 16) & 0xff),                                                                \
     (uint8_t)(((a) >> 24) & 0xff),                                                                \
     (uint8_t)((b) & 0xff),                                                                        \
     (uint8_t)(((b) >> 8) & 0xff),                                                                 \
     (uint8_t)((c) & 0xff),                                                                        \
     (uint8_t)(((c) >> 8) & 0xff),                                                                 \
     d0,                                                                                           \
     d1,                                                                                           \
     d2,                                                                                           \
     d3,                                                                                           \
     d4,                                                                                           \
     d5,                                                                                           \
     d6,                                                                                           \
     d7}

static const uint8_t IID_IDirect3D_[16] =
    IID_BYTES(0x3BBA0080, 0x2421, 0x11CF, 0xA3, 0x1A, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56);
static const uint8_t IID_IDirect3D2_[16] =
    IID_BYTES(0x6AAE1EC1, 0x662A, 0x11D0, 0x88, 0x9D, 0x00, 0xAA, 0x00, 0xBB, 0xB7, 0x6A);
// DX6 exposes distinct vtables: Device3 removes SwapTextureHandles, takes
// FVF vertex formats and adds texture-stage methods. These are not IID aliases.
static const uint8_t IID_IDirect3D3_[16] =
    IID_BYTES(0xbb223240, 0xe72b, 0x11d0, 0xa9, 0xb4, 0x00, 0xaa, 0x00, 0xc0, 0x99, 0x3e);
static const uint8_t IID_IDirect3DDevice3_[16] =
    IID_BYTES(0xb0ab3b60, 0x33d7, 0x11d1, 0xa9, 0x81, 0x00, 0xc0, 0x4f, 0xd7, 0xb1, 0x74);
static const uint8_t IID_IDirect3DViewport3_[16] =
    IID_BYTES(0xb0ab3b61, 0x33d7, 0x11d1, 0xa9, 0x81, 0x00, 0xc0, 0x4f, 0xd7, 0xb1, 0x74);
static const uint8_t IID_IDirect3DMaterial3_[16] =
    IID_BYTES(0xca9c46f4, 0xd3c5, 0x11d1, 0xb7, 0x5a, 0x00, 0x60, 0x08, 0x52, 0xb3, 0x12);
// The 9328150x block is NOT in interface-declaration order: the SDK assigns
// Viewport2 the lowest of the four. Getting it wrong makes QueryInterface
// hand back the wrong interface for a valid IID, which is worse than failing.
static const uint8_t IID_IDirect3DDevice2_[16] =
    IID_BYTES(0x93281501, 0x8CF8, 0x11D0, 0x89, 0xAB, 0x00, 0xA0, 0xC9, 0x05, 0x41, 0x29);
static const uint8_t IID_IDirect3DViewport2_[16] =
    IID_BYTES(0x93281500, 0x8CF8, 0x11D0, 0x89, 0xAB, 0x00, 0xA0, 0xC9, 0x05, 0x41, 0x29);
static const uint8_t IID_IDirect3DMaterial2_[16] =
    IID_BYTES(0x93281503, 0x8CF8, 0x11D0, 0x89, 0xAB, 0x00, 0xA0, 0xC9, 0x05, 0x41, 0x29);
static const uint8_t IID_IDirect3DTexture2_[16] =
    IID_BYTES(0x93281502, 0x8CF8, 0x11D0, 0x89, 0xAB, 0x00, 0xA0, 0xC9, 0x05, 0x41, 0x29);
// 4417C142, not 4417C145: 4417C145 is IID_IDirect3DExecuteBuffer.
static const uint8_t IID_IDirect3DLight_[16] =
    IID_BYTES(0x4417C142, 0x33AD, 0x11CF, 0x81, 0x6F, 0x00, 0x00, 0xC0, 0x20, 0x15, 0x6E);
// Direct3D 5's version 1 interfaces, reached through QueryInterface.
static const uint8_t IID_IDirect3DDevice_[16] =
    IID_BYTES(0x64108800, 0x957D, 0x11D0, 0x89, 0xAB, 0x00, 0xA0, 0xC9, 0x05, 0x41, 0x29);
static const uint8_t IID_IDirect3DViewport_[16] =
    IID_BYTES(0x4417C146, 0x33AD, 0x11CF, 0x81, 0x6F, 0x00, 0x00, 0xC0, 0x20, 0x15, 0x6E);
static const uint8_t IID_IDirect3DMaterial_[16] =
    IID_BYTES(0x4417C144, 0x33AD, 0x11CF, 0x81, 0x6F, 0x00, 0x00, 0xC0, 0x20, 0x15, 0x6E);
static const uint8_t IID_IDirect3DExecuteBuffer_[16] =
    IID_BYTES(0x4417C145, 0x33AD, 0x11CF, 0x81, 0x6F, 0x00, 0x00, 0xC0, 0x20, 0x15, 0x6E);
static const uint8_t IID_IDirect3DTexture_[16] =
    IID_BYTES(0x2CDCD9E0, 0x25A0, 0x11CF, 0xA3, 0x1A, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56);
// The device GUIDs FindDevice and CreateDevice accept.
static const uint8_t IID_IDirect3DHALDevice_[16] =
    IID_BYTES(0x84E63DE0, 0x46AA, 0x11CF, 0x81, 0x6F, 0x00, 0x00, 0xC0, 0x20, 0x15, 0x6E);
static const uint8_t IID_IDirect3DRGBDevice_[16] =
    IID_BYTES(0xA4665C60, 0x2673, 0x11CF, 0xA3, 0x1A, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56);
static const uint8_t IID_IDirect3DRampDevice_[16] =
    IID_BYTES(0xF2086B20, 0x259F, 0x11CF, 0xA3, 0x1A, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56);
static const uint8_t IID_IDirect3DMMXDevice_[16] =
    IID_BYTES(0x881949A1, 0xD6F3, 0x11D0, 0x89, 0xAB, 0x00, 0xA0, 0xC9, 0x05, 0x41, 0x29);

namespace {

// Handles the guest sees. Distinct ranges so a stray handle is recognisable
// in a log, and never zero, which D3D reserves for "none".
const uint32_t TEXTURE_HANDLE_BASE = 0x00010000u;
const uint32_t MATERIAL_HANDLE_BASE = 0x00020000u;
uint32_t g_next_texture_handle = TEXTURE_HANDLE_BASE;
uint32_t g_next_material_handle = MATERIAL_HANDLE_BASE;

// Last submitted revision per handle; the renderer still owns lease truth.
std::map<uint32_t, uint32_t> &uploaded_revisions() {
    static std::map<uint32_t, uint32_t> revisions;
    return revisions;
}
// handle -> ComObj id, for both kinds. Draws and sprite provenance resolve
// these repeatedly; lookup must not scan every texture loaded by the game.
// Keep IDs rather than pointers so com_get still rejects released objects.
std::unordered_map<uint32_t, uint32_t> &handles() {
    static auto *v = new std::unordered_map<uint32_t, uint32_t>();
    return *v;
}
void bind_handle(uint32_t h, uint32_t id) {
    handles()[h] = id;
}
ComObj *object_for_handle(uint32_t h) {
    const auto it = handles().find(h);
    return it == handles().end() ? nullptr : com_get(it->second);
}

uint32_t g_scratch = 0, g_scratch_size = 0;
uint32_t scratch(uint32_t n) {
    if (g_scratch_size < n) {
        if (g_scratch)
            heap_free(g_scratch);
        g_scratch = heap_alloc(n, true, 16);
        g_scratch_size = g_scratch ? n : 0;
    }
    if (g_scratch)
        memset(gm_ptr(g_scratch), 0, g_scratch_size);
    return g_scratch;
}

// The Direct3D interfaces are views on the DirectDraw object.
ComObj *this_d3d(X86 *c) {
    ComObj *o = com_this_arg(c);
    return (o && o->kind == K_DDRAW) ? o : nullptr;
}
ComObj *this_device(X86 *c) {
    ComObj *o = com_this_arg(c);
    return (o && o->kind == K_D3DDEVICE) ? o : nullptr;
}
// Returned interfaces follow the version of the calling device/factory.
bool version3(X86 *c) {
    ComIface f = com_iface_of(arg(c, 0));
    return f == IF_D3D3 || f == IF_D3DDEVICE3;
}
// Called through IDirect3D or IDirect3DDevice (version 1, execute buffers).
bool version1(X86 *c) {
    ComIface f = com_iface_of(arg(c, 0));
    return f == IF_D3D || f == IF_D3DDEVICE;
}
ComIface viewport_iface(X86 *c) {
    return version3(c) ? IF_D3DVIEWPORT3 : version1(c) ? IF_D3DVIEWPORT : IF_D3DVIEWPORT2;
}
uint32_t vertex_type(X86 *c, uint32_t type) {
    if (!version3(c))
        return type;
    // These SDK FVF constants describe the exact legacy 32-byte records.
    // Other layouts must be decoded explicitly, never treated as TL vertices.
    switch (type) {
    case 0x112:
        return D3DVT_VERTEX; // XYZ | NORMAL | TEX1
    case 0x1e2:
        return D3DVT_LVERTEX; // XYZ | RESERVED1 | DIFFUSE | SPECULAR | TEX1
    case 0x1c4:
        return D3DVT_TLVERTEX; // XYZRHW | DIFFUSE | SPECULAR | TEX1
    default:
        return 0;
    }
}
ComObj *this_viewport(X86 *c) {
    ComObj *o = com_this_arg(c);
    return (o && o->kind == K_VIEWPORT) ? o : nullptr;
}
ComObj *this_material(X86 *c) {
    ComObj *o = com_this_arg(c);
    return (o && o->kind == K_MATERIAL) ? o : nullptr;
}
ComObj *this_light(X86 *c) {
    ComObj *o = com_this_arg(c);
    return (o && o->kind == K_LIGHT) ? o : nullptr;
}
// IDirect3DTexture2 is a view on a DirectDraw surface, so `this` is a surface.
ComObj *this_texture(X86 *c) {
    ComObj *o = com_this_arg(c);
    return (o && o->kind == K_SURFACE) ? o : nullptr;
}

// ---------------------------------------------------------------------------
// Device capabilities
// ---------------------------------------------------------------------------
// D3DPRIMCAPS bit groups. The device advertises the full documented set for
// blending, compare and texture-blend, because the game gates on specific
// bits before it will accept a device at all: init_d3d demands particular
// dpcTriCaps blend and alpha-compare bits and rejects the device otherwise.
// Advertising a superset is a promise Task 7's renderer has to keep.
const uint32_t ALL_BLEND_CAPS = 0x00001fffu; // ZERO..BOTHINVSRCALPHA
const uint32_t ALL_CMP_CAPS = 0x000000ffu;   // NEVER..ALWAYS
const uint32_t MISC_CAPS = 0x0000007fu;      // MASKPLANES..CULLCCW
const uint32_t RASTER_CAPS = 0x00000001u     // DITHER
                             | 0x00000010u   // ZTEST
                             | 0x00000020u   // SUBPIXEL
                             | 0x00000040u   // SUBPIXELX
                             | 0x00000080u   // FOGVERTEX
                             | 0x00000100u   // FOGTABLE
                             | 0x00001000u   // ANTIALIASEDGES
                             | 0x00004000u;  // ZBIAS
const uint32_t SHADE_CAPS = 0x00000001u      // COLORFLATMONO
                            | 0x00000002u    // COLORFLATRGB
                            | 0x00000004u    // COLORGOURAUDMONO
                            | 0x00000008u    // COLORGOURAUDRGB
                            | 0x00000040u    // SPECULARFLATMONO
                            | 0x00000080u    // SPECULARFLATRGB
                            | 0x00000100u    // SPECULARGOURAUDMONO
                            | 0x00000200u    // SPECULARGOURAUDRGB
                            | 0x00001000u    // ALPHAFLATBLEND
                            | 0x00004000u    // ALPHAGOURAUDBLEND
                            | 0x00040000u    // FOGFLAT
                            | 0x00080000u;   // FOGGOURAUD
// PERSPECTIVE | ALPHA | TRANSPARENCY. POW2 and SQUAREONLY are deliberately
// clear: they are restrictions on the caller, not features.
const uint32_t TEXTURE_CAPS = 0x0000000du;
const uint32_t TEXFILTER_CAPS = 0x0000003fu;  // NEAREST..LINEARMIPLINEAR
const uint32_t TEXBLEND_CAPS = 0x000000ffu;   // DECAL..ADD
const uint32_t TEXADDRESS_CAPS = 0x0000001fu; // WRAP..INDEPENDENTUV
const uint32_t DEV_CAPS = 0x00000001u         // FLOATTLVERTEX
                          | 0x00000010u       // EXECUTESYSTEMMEMORY
                          | 0x00000020u       // EXECUTEVIDEOMEMORY
                          | 0x00000040u       // TLVERTEXSYSTEMMEMORY
                          | 0x00000080u       // TLVERTEXVIDEOMEMORY
                          | 0x00000100u       // TEXTURESYSTEMMEMORY
                          | 0x00000200u       // TEXTUREVIDEOMEMORY
                          | 0x00000400u       // DRAWPRIMTLVERTEX
                          | 0x00000800u       // CANRENDERAFTERFLIP
                          | 0x00002000u       // DRAWPRIMITIVES2
                          | 0x00080000u;      // HWRASTERIZATION

void write_primcaps(uint32_t a) {
    gm_zero(a, D3DPRIMCAPS_SIZE);
    wr32(a + D3DPC_OFF_dwSize, D3DPRIMCAPS_SIZE);
    wr32(a + D3DPC_OFF_dwMiscCaps, MISC_CAPS);
    wr32(a + D3DPC_OFF_dwRasterCaps, RASTER_CAPS);
    wr32(a + D3DPC_OFF_dwZCmpCaps, ALL_CMP_CAPS);
    wr32(a + D3DPC_OFF_dwSrcBlendCaps, ALL_BLEND_CAPS);
    wr32(a + D3DPC_OFF_dwDestBlendCaps, ALL_BLEND_CAPS);
    wr32(a + D3DPC_OFF_dwAlphaCmpCaps, ALL_CMP_CAPS);
    wr32(a + D3DPC_OFF_dwShadeCaps, SHADE_CAPS);
    wr32(a + D3DPC_OFF_dwTextureCaps, TEXTURE_CAPS);
    wr32(a + D3DPC_OFF_dwTextureFilterCaps, TEXFILTER_CAPS);
    wr32(a + D3DPC_OFF_dwTextureBlendCaps, TEXBLEND_CAPS);
    wr32(a + D3DPC_OFF_dwTextureAddressCaps, TEXADDRESS_CAPS);
    wr32(a + D3DPC_OFF_dwStippleWidth, 0);
    wr32(a + D3DPC_OFF_dwStippleHeight, 0);
}

// `hardware` distinguishes the HAL description from the HEL (software) one;
// the game's device search asks for hardware.
void write_device_desc_full(uint32_t a, bool hardware) {
    if (!a || !gm_valid(a, D3DDEVICEDESC_SIZE))
        return;
    gm_zero(a, D3DDEVICEDESC_SIZE);
    wr32(a + D3DDD_OFF_dwSize, D3DDEVICEDESC_SIZE);
    wr32(a + D3DDD_OFF_dwFlags,
         D3DDD_COLORMODEL | D3DDD_DEVCAPS | D3DDD_TRANSFORMCAPS | D3DDD_LIGHTINGCAPS |
             D3DDD_BCLIPPING | D3DDD_LINECAPS | D3DDD_TRICAPS | D3DDD_DEVICERENDERBITDEPTH |
             D3DDD_DEVICEZBUFFERBITDEPTH | D3DDD_MAXBUFFERSIZE | D3DDD_MAXVERTEXCOUNT);
    wr32(a + D3DDD_OFF_dcmColorModel, D3DCOLOR_RGB);
    wr32(a + D3DDD_OFF_dwDevCaps, hardware ? DEV_CAPS : (DEV_CAPS & ~0x00080000u));
    wr32(a + D3DDD_OFF_dtcTransformCaps + 0, 8);
    wr32(a + D3DDD_OFF_dtcTransformCaps + 4, 1); // D3DTRANSFORMCAPS_CLIP
    wr32(a + D3DDD_OFF_bClipping, 1);
    wr32(a + D3DDD_OFF_dlcLightingCaps + 0, 16);
    wr32(a + D3DDD_OFF_dlcLightingCaps + 4, 0x0f); // POINT|SPOT|DIRECTIONAL|PARALLELPOINT
    wr32(a + D3DDD_OFF_dlcLightingCaps + 8, 1);    // D3DLIGHTINGMODEL_RGB
    wr32(a + D3DDD_OFF_dlcLightingCaps + 12, 8);   // dwNumLights
    write_primcaps(a + D3DDD_OFF_dpcLineCaps);
    write_primcaps(a + D3DDD_OFF_dpcTriCaps);
    wr32(a + D3DDD_OFF_dwDeviceRenderBitDepth, 0x00000c00u);  // DDBD_8 | DDBD_16
    wr32(a + D3DDD_OFF_dwDeviceZBufferBitDepth, 0x00000400u); // DDBD_16
    wr32(a + D3DDD_OFF_dwMaxBufferSize, 0);
    wr32(a + D3DDD_OFF_dwMaxVertexCount, 65535);
    wr32(a + D3DDD_OFF_dwMinTextureWidth, 1);
    wr32(a + D3DDD_OFF_dwMinTextureHeight, 1);
    wr32(a + D3DDD_OFF_dwMaxTextureWidth, 2048);
    wr32(a + D3DDD_OFF_dwMaxTextureHeight, 2048);
    wr32(a + D3DDD_OFF_dwMaxTextureRepeat, 2048);
    wr32(a + D3DDD_OFF_dwMaxTextureAspectRatio, 2048);
    wr32(a + D3DDD_OFF_dwMaxAnisotropy, 1);
    wrf32(a + D3DDD_OFF_dvGuardBandLeft, -32768.0f);
    wrf32(a + D3DDD_OFF_dvGuardBandTop, -32768.0f);
    wrf32(a + D3DDD_OFF_dvGuardBandRight, 32768.0f);
    wrf32(a + D3DDD_OFF_dvGuardBandBottom, 32768.0f);
    wrf32(a + D3DDD_OFF_dvExtentsAdjust, 0.0f);
    wr32(a + D3DDD_OFF_dwStencilCaps, 0);
    wr32(a + D3DDD_OFF_dwFVFCaps, 1);
    wr32(a + D3DDD_OFF_dwTextureOpCaps, 0);
    wr16(a + D3DDD_OFF_wMaxTextureBlendStages, 1);
    wr16(a + D3DDD_OFF_wMaxSimultaneousTextures, 1);
}

// D3DDEVICEDESC grew with each DirectX: 172 bytes for IDirect3D (DX3/5 v1),
// 204 for IDirect3D2 (DX5) and 252 for IDirect3D3 (DX6). Direct3D writes the
// size the caller's version knows, and games copy the description by the
// dwSize it reports: writing 252 into a DX5 game's 204-byte struct overruns
// its stack frame.
const uint32_t D3DDEVICEDESC_V1_SIZE = 172, D3DDEVICEDESC_V2_SIZE = 204;
bool device_desc_size_known(uint32_t size) {
    return size == D3DDEVICEDESC_V1_SIZE || size == D3DDEVICEDESC_V2_SIZE ||
           size == D3DDEVICEDESC_SIZE;
}
void write_device_desc(uint32_t a, bool hardware, uint32_t size = D3DDEVICEDESC_SIZE) {
    if (size >= D3DDEVICEDESC_SIZE) {
        write_device_desc_full(a, hardware);
        return;
    }
    if (!a || !gm_valid(a, size))
        return;
    static uint32_t full = 0;
    if (!full)
        full = heap_alloc(D3DDEVICEDESC_SIZE, true, 16);
    if (!full)
        return;
    write_device_desc_full(full, hardware);
    memcpy(gm_ptr(a), gm_ptr(full), size);
    wr32(a + D3DDD_OFF_dwSize, size);
}

// ---------------------------------------------------------------------------
// The render target.
//
// A HAL device rasterizes into the DirectDraw surface it was given, and the
// game blits over the same pixels and flips. The host draws on the GPU, so the
// two only meet if the host copies its result back into that surface before
// anything else touches it. These three functions are the whole of that
// bookkeeping on this side: which surface it is, how to describe it, and when
// to tell the host to catch up.
// ---------------------------------------------------------------------------
uint32_t g_render_target = 0; // surface id, 0 when there is no device
// Latched the first time a device names a target. Until then no surface can
// have anything waiting in the host, and a Lock or a Blt need not ask.
bool g_render_target_ever = false;
// True from the moment mem_init() discards the guest arena until a device
// names a target in the new one. Every pixel pointer the host holds is stale in
// that window, so a flush would not merely be pointless: it would write through
// a dangling guest address. Nothing may ask for one.
bool g_arena_discarded = false;

void describe_surface(const ComObj *s, HostD3DSurface *out) {
    memset(out, 0, sizeof *out);
    out->id = s->id;
    out->pixels = s->pixels ? gm_ptr(s->pixels) : nullptr;
    out->width = (int32_t)s->width;
    out->height = (int32_t)s->height;
    out->pitch = (int32_t)s->pitch;
    out->bpp = (int32_t)s->bpp;
    out->rmask = s->rmask;
    out->gmask = s->gmask;
    out->bmask = s->bmask;
    const ComObj *pal = s->bpp <= 8 ? ddraw_effective_palette(s) : nullptr;
    out->palette = pal ? pal->pal : nullptr;
}

void set_render_target(ComObj *s) {
    // Whatever the device drew into the target it is leaving belongs in that
    // surface's own memory before the target changes identity. Every path that
    // changes it comes through here - CreateDevice, SetRenderTarget and the
    // device's own destruction - so this is the one place it has to be said.
    if (g_render_target && (!s || s->id != g_render_target)) {
        ComObj *old = com_get(g_render_target);
        if (old)
            d3d_flush_surface(old, "d3d");
    }
    g_render_target = s ? s->id : 0;
    if (g_render_target) {
        g_render_target_ever = true;
        g_arena_discarded = false;
    }
    if (!host_d3d_legacy_writeback())
        return; // acquire only at the first GPU write
    if (!s) {
        host_d3d_set_render_target(nullptr);
        return;
    }
    HostD3DSurface d;
    describe_surface(s, &d);
    host_d3d_bind_generation(&d, ddraw_surface_generation(s->id), host_frame_current().id);
}

void encode_snapshot(HostD3DDrawSnapshot *d) {
    if (ComObj *target = com_get(g_render_target)) {
        HostD3DSurface surface;
        describe_surface(target, &surface);
        host_d3d_bind_generation(&surface, ddraw_surface_generation(target->id),
                                 host_frame_current().id);
        HostDirtyRect bounds =
            d->kind == HOST_DRAW_CLEAR
                ? HostDirtyRect{0, 0, surface.width, surface.height}
                : HostDirtyRect{std::max(0, d->screen_min_x), std::max(0, d->screen_min_y),
                                std::min(surface.width, d->screen_max_x),
                                std::min(surface.height, d->screen_max_y)};
        if (host_d3d_accepts_draw())
            host_d3d_mark_dirty(target->id, ddraw_surface_generation(target->id), bounds);
    }
    host_d3d_draw(d);
}

// ---------------------------------------------------------------------------
// Draw submission
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// The draw snapshot
//
// Everything the renderer needs, COPIED into the frame's arena at submission.
// The old command struct pointed straight into guest memory - vertices,
// indices, the device's own render-state array, its matrices - which is only
// correct while the guest is stopped inside DrawPrimitive. A frame is
// composited later, by which point the guest has reused its vertex buffer for
// the next draw and moved its matrices on. Every one of those pointers is a
// copy now, and the render state travels by value.
// ---------------------------------------------------------------------------

// One 4x4 column-major multiply, for screen bounds. D3D treats a transform the
// guest never set as identity, so an absent matrix is skipped rather than
// treated as zero.
void mat_mul(const float *a, const float *b, float *out) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) {
            float v = 0.0f;
            for (int k = 0; k < 4; ++k)
                v += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = v;
        }
}

// Where a draw lands on the screen, which is what the interleaving rule and
// the HUD rule are both asked about later.
//
// A D3DVT_TLVERTEX draw is already in screen space: its sx, sy ARE the answer.
// Anything else is transformed the way the device would - world, view,
// projection, then the viewport map - because bounds computed from untransformed
// model coordinates would be a different rectangle from the one drawn.
void screen_bounds(const HostD3DDrawSnapshot *d, int32_t *min_x, int32_t *min_y, int32_t *max_x,
                   int32_t *max_y) {
    const int32_t vx = d->state.viewport[0], vy = d->state.viewport[1];
    const int32_t vw = d->state.viewport[2], vh = d->state.viewport[3];
    // An empty draw covers nothing, and an empty rectangle says so: min above
    // max, so no intersection test can ever match it.
    *min_x = vx + vw;
    *min_y = vy + vh;
    *max_x = vx;
    *max_y = vy;
    if (!d->vertices || !d->vertex_count)
        return;

    float m[16];
    bool transform = false;
    if (d->fvf != D3DVT_TLVERTEX) {
        float acc[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        // The snapshot's own copy, not the device's: by composite time the
        // device has moved on, and these bounds belong to the draw.
        for (uint32_t t : {(uint32_t)D3DTRANSFORMSTATE_WORLD, (uint32_t)D3DTRANSFORMSTATE_VIEW,
                           (uint32_t)D3DTRANSFORMSTATE_PROJECTION}) {
            if (!d->state.transform_set[t])
                continue;
            float next[16];
            mat_mul(d->state.transform[t], acc, next);
            memcpy(acc, next, sizeof acc);
            transform = true;
        }
        memcpy(m, acc, sizeof m);
    }

    const uint8_t *v = (const uint8_t *)d->vertices;
    for (uint32_t i = 0; i < d->vertex_count; ++i) {
        float p[4];
        memcpy(p, v + (size_t)i * d->vertex_stride, sizeof(float) * 3);
        p[3] = 1.0f;
        float sx, sy;
        if (d->fvf == D3DVT_TLVERTEX) {
            sx = p[0];
            sy = p[1];
        } else {
            float o[4] = {p[0], p[1], p[2], 1.0f};
            if (transform) {
                for (int r = 0; r < 4; ++r)
                    o[r] = m[0 * 4 + r] * p[0] + m[1 * 4 + r] * p[1] + m[2 * 4 + r] * p[2] +
                           m[3 * 4 + r] * p[3];
            }
            // A vertex behind the eye has no screen position; the draw is
            // reported as covering the whole viewport rather than a rectangle
            // computed from a division by something at or below zero.
            if (!(o[3] > 0.0001f)) {
                *min_x = vx;
                *min_y = vy;
                *max_x = vx + vw;
                *max_y = vy + vh;
                return;
            }
            sx = (float)vx + ((o[0] / o[3]) * 0.5f + 0.5f) * (float)vw;
            sy = (float)vy + (0.5f - (o[1] / o[3]) * 0.5f) * (float)vh;
        }
        int32_t ix = (int32_t)(sx < 0.0f ? sx - 0.5f : sx + 0.5f);
        int32_t iy = (int32_t)(sy < 0.0f ? sy - 0.5f : sy + 0.5f);
        if (ix < *min_x)
            *min_x = ix;
        if (iy < *min_y)
            *min_y = iy;
        // EXCLUSIVE, like Clear's rectangles and like every other rectangle in
        // this API: the vertex at x is covered, so the bound past it is x + 1.
        // T5's intersection predicate reads both kinds and one convention is
        // the only way it can.
        if (ix + 1 > *max_x)
            *max_x = ix + 1;
        if (iy + 1 > *max_y)
            *max_y = iy + 1;
    }
}

// The device's render state, matrices, viewport, background material and
// lights, all by value into the frame arena.
void fill_state(const ComObj *dev, HostD3DRenderState &st) {
    memset(&st, 0, sizeof st);
    for (uint32_t i = 0; i < HOST_D3D_RENDERSTATE_MAX && i < D3D_RENDERSTATE_MAX; ++i)
        st.render_state[i] = dev->render_state[i];
    // By D3DTRANSFORMSTATE index, not packed: the snapshot and the guest use
    // the same numbering, so there is no mapping table to drift.
    for (uint32_t i = 0; i < HOST_D3D_TRANSFORM_MAX && i < D3DTRANSFORMSTATE_MAX; ++i) {
        st.transform_set[i] = dev->transform_set[i] ? 1 : 0;
        if (dev->transform_set[i])
            memcpy(st.transform[i], dev->transform[i], sizeof st.transform[i]);
    }
    const ComObj *vp = dev->current_viewport ? com_get(dev->current_viewport) : nullptr;
    if (vp) {
        st.viewport[0] = (int32_t)vp->vp_x;
        st.viewport[1] = (int32_t)vp->vp_y;
        st.viewport[2] = (int32_t)vp->vp_w;
        st.viewport[3] = (int32_t)vp->vp_h;
        st.viewport_minz = vp->vp_minz;
        st.viewport_maxz = vp->vp_maxz;
        // A version 1 D3DVIEWPORT's z range is not a depth range: version 1
        // maps z/w to 0..1 whatever it says, and Retained Mode leaves both 0.
        if (!vp->vp_v2 && !(vp->vp_minz < vp->vp_maxz)) {
            st.viewport_minz = 0.0f;
            st.viewport_maxz = 1.0f;
        }
    } else {
        const ComObj *rt = dev->render_target ? com_get(dev->render_target) : nullptr;
        st.viewport[2] = rt ? (int32_t)rt->width : 0;
        st.viewport[3] = rt ? (int32_t)rt->height : 0;
        st.viewport_maxz = 1.0f;
    }

    // The background material's own record, and every light attached to the
    // viewport, copied. A handle would be a way to read their CURRENT values
    // at composite time, by which point the guest may have changed or released
    // them.
    if (vp && vp->vp_background) {
        const ComObj *m = object_for_handle(vp->vp_background);
        if (m && m->kind == K_MATERIAL && !m->blob.empty()) {
            void *p = ddraw_frame_alloc((uint32_t)m->blob.size(), 8);
            if (p) {
                memcpy(p, m->blob.data(), m->blob.size());
                st.material = (const uint8_t *)p;
                st.material_bytes = (uint32_t)m->blob.size();
            }
        }
    }
    if (vp && !vp->lights.empty()) {
        uint32_t n = (uint32_t)vp->lights.size();
        HostD3DLightValue *lv = (HostD3DLightValue *)ddraw_frame_alloc(
            n * (uint32_t)sizeof(HostD3DLightValue), (uint32_t)alignof(HostD3DLightValue));
        if (lv) {
            uint32_t kept = 0;
            for (uint32_t id : vp->lights) {
                const ComObj *l = com_get(id);
                if (!l || l->blob.empty())
                    continue;
                void *p = ddraw_frame_alloc((uint32_t)l->blob.size(), 8);
                if (!p)
                    continue;
                memcpy(p, l->blob.data(), l->blob.size());
                lv[kept].handle = l->id;
                lv[kept].bytes = (uint32_t)l->blob.size();
                lv[kept].data = (const uint8_t *)p;
                ++kept;
            }
            st.lights = lv;
            st.light_count = kept;
        }
    }
}

bool draw_inside(const HostD3DDrawSnapshot *d, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    if (!d || d->kind != HOST_DRAW_PRIMITIVE || !d->vertices || !d->vertex_count)
        return false;
    float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    for (uint32_t t : {1u, 2u, 3u})
        if (d->state.transform_set[t]) {
            float next[16];
            mat_mul(d->state.transform[t], m, next);
            memcpy(m, next, sizeof m);
        }
    for (uint32_t i = 0; i < d->vertex_count; ++i) {
        float p[3];
        memcpy(p, (const uint8_t *)d->vertices + (size_t)i * d->vertex_stride, sizeof p);
        float x = p[0], y = p[1];
        if (d->fvf != D3DVT_TLVERTEX) {
            float w = m[3] * p[0] + m[7] * p[1] + m[11] * p[2] + m[15];
            if (!(w > 0.0001f))
                return false;
            float cx = m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12];
            float cy = m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13];
            x = d->state.viewport[0] + (cx / w * 0.5f + 0.5f) * d->state.viewport[2];
            y = d->state.viewport[1] + (0.5f - cy / w * 0.5f) * d->state.viewport[3];
        }
        if (!(x >= x0 && x < x1 && y >= y0 && y < y1))
            return false;
    }
    return true;
}

// Direct3D lighting for D3DVT_VERTEX, done here so the renderer receives
// D3DVT_LVERTEX with the lit colour: the current material (D3DLIGHTSTATE_
// MATERIAL), the ambient light state and the current viewport's lights, with
// normals taken into world space. Only when the game set a material or lights;
// otherwise the vertices go on unlit as before.
//
// Two readings, measured against the one Direct3D 5 game tested so far:
// an ambient with zero RGB carries its level in the top byte (0xC0000000 is a
// light grey; its locked-track maps use 0x40000000 to dim), and a point light
// that also has a direction is treated as directional (its menu lights sit
// far from the map, which strict point-light maths leaves black); [direct3d]
// strict_point_lights turns that second reading off.
static uint32_t rd32_host(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static float f32_at(const uint8_t *p, uint32_t off) {
    float v;
    memcpy(&v, p + off, 4);
    return v;
}
static bool light_vertices(const ComObj *dev, uint8_t *verts, uint32_t count) {
    const ComObj *mat = nullptr;
    if (uint32_t h = dev->light_state[1]) { // D3DLIGHTSTATE_MATERIAL
        const ComObj *m = object_for_handle(h);
        if (m && m->kind == K_MATERIAL && m->blob.size() >= 68)
            mat = m;
    }
    const ComObj *vp = dev->current_viewport ? com_get(dev->current_viewport) : nullptr;
    struct L {
        uint32_t type;
        float color[3], pos[3], dir[3], range, att[3];
    };
    std::vector<L> lights;
    if (vp)
        for (uint32_t id : vp->lights) {
            const ComObj *o = com_get(id);
            if (!o || o->blob.size() < 68)
                continue;
            const uint8_t *b = o->blob.data();
            // D3DLIGHT2 (80 bytes) has dwFlags; D3DLIGHT is always active.
            if (o->blob.size() >= 80 && rd32_host(b + 76) && !(rd32_host(b + 76) & 1))
                continue; // not D3DLIGHT_ACTIVE
            L l{};
            l.type = rd32_host(b + 4);
            for (int k = 0; k < 3; ++k) {
                l.color[k] = f32_at(b, 8 + 4 * k);
                l.pos[k] = f32_at(b, 24 + 4 * k);
                l.dir[k] = f32_at(b, 36 + 4 * k);
                l.att[k] = f32_at(b, 56 + 4 * k);
            }
            l.range = f32_at(b, 48);
            lights.push_back(l);
        }
    if (!mat && lights.empty())
        return false;
    uint32_t amb = dev->light_state[2]; // D3DLIGHTSTATE_AMBIENT
    if (!(amb & 0xffffffu))
        amb = (amb >> 24) * 0x010101u;
    const float ambient[3] = {((amb >> 16) & 255) / 255.0f, ((amb >> 8) & 255) / 255.0f,
                              (amb & 255) / 255.0f};
    float diffuse[4] = {1, 1, 1, 1}, mamb[3] = {1, 1, 1}, emissive[3] = {0, 0, 0};
    if (mat) {
        const uint8_t *b = mat->blob.data();
        for (int k = 0; k < 4; ++k)
            diffuse[k] = f32_at(b, 4 + 4 * k);
        for (int k = 0; k < 3; ++k) {
            mamb[k] = f32_at(b, 20 + 4 * k);
            emissive[k] = f32_at(b, 52 + 4 * k);
        }
    }
    static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const float *w = dev->transform_set[1] ? dev->transform[1] : identity; // WORLD, row-major
    auto to255 = [](float v) { return (uint32_t)std::clamp((int)std::lround(v * 255), 0, 255); };
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t *v = verts + i * 32;
        float x = f32_at(v, 0), y = f32_at(v, 4), z = f32_at(v, 8);
        float nx = f32_at(v, 12), ny = f32_at(v, 16), nz = f32_at(v, 20);
        float wn[3] = {nx * w[0] + ny * w[4] + nz * w[8], nx * w[1] + ny * w[5] + nz * w[9],
                       nx * w[2] + ny * w[6] + nz * w[10]};
        float len = std::sqrt(wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2]);
        if (len > 0)
            for (float &e : wn)
                e /= len;
        float wp[3] = {x * w[0] + y * w[4] + z * w[8] + w[12],
                       x * w[1] + y * w[5] + z * w[9] + w[13],
                       x * w[2] + y * w[6] + z * w[10] + w[14]};
        float rgb[3];
        for (int k = 0; k < 3; ++k)
            rgb[k] = emissive[k] + ambient[k] * mamb[k];
        for (const L &l : lights) {
            bool has_dir = l.dir[0] != 0 || l.dir[1] != 0 || l.dir[2] != 0;
            float lv[3], att = 1;
            if (l.type == 3 || l.type == 4 ||
                (l.type == 1 && has_dir &&
                 !RECOMP_STRICT_POINT_LIGHTS)) { // DIRECTIONAL, PARALLELPOINT
                for (int k = 0; k < 3; ++k)
                    lv[k] = -l.dir[k];
            } else {
                for (int k = 0; k < 3; ++k)
                    lv[k] = l.pos[k] - wp[k];
                float d = std::sqrt(lv[0] * lv[0] + lv[1] * lv[1] + lv[2] * lv[2]);
                if (l.range > 0 && d > l.range)
                    continue;
                float q = l.att[0] + l.att[1] * d + l.att[2] * d * d;
                att = q > 0 ? 1 / q : 1;
            }
            float ll = std::sqrt(lv[0] * lv[0] + lv[1] * lv[1] + lv[2] * lv[2]);
            if (ll <= 0)
                continue;
            float dot = (wn[0] * lv[0] + wn[1] * lv[1] + wn[2] * lv[2]) / ll;
            if (dot <= 0)
                continue;
            for (int k = 0; k < 3; ++k)
                rgb[k] += l.color[k] * diffuse[k] * dot * att;
        }
        uint32_t color =
            to255(diffuse[3]) << 24 | to255(rgb[0]) << 16 | to255(rgb[1]) << 8 | to255(rgb[2]);
        // D3DLVERTEX: x y z reserved color specular tu tv; tu/tv stay at 24/28.
        uint32_t zero = 0;
        memcpy(v + 12, &zero, 4);
        memcpy(v + 16, &color, 4);
        memcpy(v + 20, &zero, 4);
    }
    return true;
}

// The one path every draw takes. `vertices` and `indices` are guest addresses;
// `flags` are DrawPrimitive's D3DDP_ flags.
void submit(X86 *c, ComObj *dev, uint32_t prim, uint32_t vtype, uint32_t vertices, uint32_t vcount,
            uint32_t indices, uint32_t icount, uint32_t flags = 0) {
    uint32_t stride = d3d_vertex_stride(vtype);
    if (!stride) {
        log_once("d3d.vtype",
                 "d3d: vertex type %u is not one of D3DVT_VERTEX/"
                 "LVERTEX/TLVERTEX; the draw is dropped",
                 vtype);
        return;
    }
    // stride * vcount is guest-controlled and wraps in 32 bits: a count of
    // 0x08000001 with a 32-byte stride validates 32 bytes and would then hand
    // the host the untruncated count. Both spans are checked in 64 bits.
    if (!vertices || !vcount || !gm_fits_n(vertices, vcount, stride)) {
        log_once("d3d.vbad", "d3d: draw of %u vertices at %08x does not fit in guest memory",
                 vcount, vertices);
        return;
    }
    if (indices && (!icount || !gm_fits_n(indices, icount, 2))) {
        log_once("d3d.ibad", "d3d: draw of %u indices at %08x does not fit in guest memory", icount,
                 indices);
        return;
    }
    // Every index has to name a vertex that exists, or the host would read
    // past the vertex array the guest supplied.
    if (indices) {
        for (uint32_t i = 0; i < icount; ++i) {
            if (rd16(indices + i * 2) >= vcount) {
                log_once("d3d.irange",
                         "d3d: index %u of %u is %u, outside a %u-vertex array; "
                         "the draw is dropped",
                         i, icount, rd16(indices + i * 2), vcount);
                return;
            }
        }
    }
    if (!dev->in_scene) {
        log_once("d3d.noscene",
                 "d3d: DrawPrimitive outside BeginScene/EndScene; forwarding anyway");
    }

    // The snapshot and everything in it live in the frame's arena, so the
    // guest may reuse its vertex buffer the moment this returns.
    HostD3DDrawSnapshot *d = (HostD3DDrawSnapshot *)ddraw_frame_alloc(
        (uint32_t)sizeof(HostD3DDrawSnapshot), (uint32_t)alignof(HostD3DDrawSnapshot));
    if (!d)
        return;
    memset(d, 0, sizeof *d);
    d->seq = ddraw_next_seq();
    d->kind = HOST_DRAW_PRIMITIVE;
    d->primitive_type = prim;
    d->fvf = vtype;
    d->vertex_stride = stride;
    d->vertex_count = vcount;
    d->vertices = ddraw_frame_alloc(vcount * stride, 16);
    if (!d->vertices)
        return;
    memcpy((void *)d->vertices, gm_ptr(vertices), (size_t)vcount * stride);
    constexpr uint32_t D3DDP_DONOTLIGHT = 0x10;
    if (vtype == D3DVT_VERTEX && !(flags & D3DDP_DONOTLIGHT) &&
        light_vertices(dev, (uint8_t *)d->vertices, vcount))
        d->fvf = D3DVT_LVERTEX;
    if (indices && icount) {
        void *ip = ddraw_frame_alloc(icount * 2u, 2);
        if (!ip)
            return;
        memcpy(ip, gm_ptr(indices), (size_t)icount * 2u);
        d->indices = (const uint16_t *)ip;
        d->index_count = icount;
    }
    d->texture_handle = dev->render_state[D3DRENDERSTATE_TEXTUREHANDLE];
    // The renderer holds a resolved copy of the texture, so a draw must not
    // sample one whose pixels have moved on. Every path that writes a surface
    // uploads immediately when it already has a handle, so this normally has
    // nothing to do; it is here so that a write through a path added later is
    // still seen by the draw that follows it rather than by the one after.
    if (d->texture_handle) {
        ComObj *t = object_for_handle(d->texture_handle);
        if (t && t->tex_dirty)
            d3d_upload_texture(t);
        // The revision this draw samples, held by the frame until it retires.
        // Without the lease the guest's next upload would replace the pixels
        // under a frame that has not been composited yet.
        d->texture_revision = t ? ddraw_surface_revision(t->id) : 0;
        // A revision the renderer never received cannot be held, and a draw
        // naming one would sample nothing and draw untextured. That happens
        // without any write to the texture at all: a Flip or a SetSurfaceDesc
        // moves a surface's revision, and the texture was last uploaded under
        // the old one. Upload and ask again.
        if (t && !ddraw_frame_lease_texture(d->texture_handle, d->texture_revision)) {
            uploaded_revisions().erase(d->texture_handle);
            d3d_upload_texture(t);
            d->texture_revision = ddraw_surface_revision(t->id);
            if (!ddraw_frame_lease_texture(d->texture_handle, d->texture_revision)) {
                log_once("d3d.tex.norev",
                         "d3d: texture %u revision %u could not be held even after "
                         "uploading it; the draw samples whatever the renderer has",
                         d->texture_handle, d->texture_revision);
            }
        }
    }
    fill_state(dev, d->state);
    screen_bounds(d, &d->screen_min_x, &d->screen_min_y, &d->screen_max_x, &d->screen_max_y);
    ddraw_note_render_surface(g_render_target);
    ddraw_record_draw(d);
    host_sprite_record_draw(d);
    encode_snapshot(d);
    (void)c;
}

// ===========================================================================
// IDirect3DTexture2 (a view on a DirectDraw surface)
// ===========================================================================
void Texture_GetHandle(X86 *c) {
    ComObj *s = this_texture(c);
    uint32_t dev_ptr = arg(c, 1);
    uint32_t out = arg(c, 2);
    ComObj *dev = dev_ptr ? com_this(dev_ptr) : nullptr;
    if (!s || !out) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (dev && dev->kind != K_D3DDEVICE) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (!s->texture_handle) {
        s->texture_handle = g_next_texture_handle++;
        bind_handle(s->texture_handle, s->id);
        d3d_upload_texture(s);
    } else if (s->tex_dirty) {
        // Filled before anything asked for the handle again. The original
        // calls GetHandle 2242 times for far fewer surfaces, so this is the
        // ordinary way a texture that was written by blit gets its pixels to
        // the renderer.
        d3d_upload_texture(s);
    }
    com_out_ptr(out, s->texture_handle);
    com_ret(c, D3D_OK_);
}

void Texture_PaletteChanged(X86 *c) {
    ComObj *s = this_texture(c);
    if (!s) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    // The indices did not move, but what they RESOLVE to did, and the renderer
    // holds expanded pixels. That is a new content revision by the only
    // definition that matters here - the bytes the renderer would upload are
    // different - so a frame holding the old one keeps the old colours.
    ddraw_before_write(s);
    ddraw_after_write(s);
    if (s->texture_handle)
        d3d_upload_texture(s);
    com_ret(c, D3D_OK_);
}

// Copy a surface into a texture and publish a new content revision. Preserve leased
// frame bytes before the CPU write, then carry its palette and color key to the host.
void Texture_Load(X86 *c) {
    ComObj *dst = this_texture(c);
    uint32_t src_ptr = arg(c, 1);
    ComObj *src = src_ptr ? com_this(src_ptr) : nullptr;
    if (!dst || !src || src->kind != K_SURFACE) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    // Load copies the source surface into this texture, as the real method
    // does when moving a system-memory texture into video memory.
    if (dst->width != src->width || dst->height != src->height || dst->bpp != src->bpp) {
        log_once("d3d.load.mismatch",
                 "d3d: Texture Load from a %ux%ux%u surface into a %ux%ux%u texture; "
                 "copying the overlapping rows only",
                 src->width, src->height, src->bpp, dst->width, dst->height, dst->bpp);
    }
    // Load reads the source's pixels, which is one of the readers the
    // coherence contract names and the only one that was not counted.
    ddraw_note_texture_load();
    // And it is about to WRITE the destination's. Any frame holding the
    // destination's current revision has its bytes copied now, and the
    // revision moves, so the upload below carries a revision nobody has
    // leased. Without this the upload replaced a texture a frame was still
    // holding, under the same key - exactly what the lease exists to prevent.
    ddraw_before_write(dst);
    // Both sides are about to be read and written with the CPU, and either
    // could be the device's render target.
    d3d_read_surface(src, nullptr, HOST_READ_TEXTURE_LOAD);
    d3d_flush_surface(dst, "d3d");
    if (dst->pixels && src->pixels) {
        uint32_t rows = dst->height < src->height ? dst->height : src->height;
        uint32_t row_bytes = dst->pitch < src->pitch ? dst->pitch : src->pitch;
        for (uint32_t y = 0; y < rows; ++y)
            memcpy(gm_ptr(dst->pixels + y * dst->pitch), gm_ptr(src->pixels + y * src->pitch),
                   row_bytes);
        HostBlitRecord write{};
        write.seq = ddraw_next_seq();
        write.is_upload = 1;
        write.dst = dst->id;
        write.dst_generation = ddraw_surface_generation(dst->id);
        write.src.surface = HOST_SRC_CPU;
        write.cpu_bpp = (uint8_t)dst->bpp;
        write.cpu_pitch = (int32_t)dst->pitch;
        write.cpu_pixels = (const uint8_t *)gm_ptr(dst->pixels);
        write.w = (int32_t)std::min(dst->width, row_bytes / (dst->bpp == 8 ? 1u : 2u));
        write.h = (int32_t)rows;
        d3d_cpu_write(dst, &write);
    }
    // The colour key travels with the data: a keyed source texture stays keyed.
    if (src->has_ckey_src) {
        dst->has_ckey_src = true;
        dst->ckey_src_lo = src->ckey_src_lo;
        dst->ckey_src_hi = src->ckey_src_hi;
    }
    if (src->palette_obj && !dst->palette_obj) {
        ComObj *p = com_get(src->palette_obj);
        if (p) {
            dst->palette_obj = p->id;
            com_addref(p);
        }
    }
    // The destination holds different pixels now.
    ddraw_after_write(dst);
    if (!dst->texture_handle) {
        dst->texture_handle = g_next_texture_handle++;
        bind_handle(dst->texture_handle, dst->id);
    }
    d3d_upload_texture(dst);
    com_ret(c, D3D_OK_);
}

const ComMethod g_texture2[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"GetHandle", 3, Texture_GetHandle},
    {"PaletteChanged", 3, Texture_PaletteChanged},
    {"Load", 2, Texture_Load},
};

// ===========================================================================
// IDirect3DMaterial2
// ===========================================================================
void Material_SetMaterial(X86 *c) {
    ComObj *m = this_material(c);
    uint32_t src = arg(c, 1);
    if (!m || !src || !gm_valid(src, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    uint32_t size = rd32(src);
    if (size < 8 || size > 256 || !gm_valid(src, size)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    m->blob.assign(gm_ptr(src), gm_ptr(src) + size);
    com_ret(c, D3D_OK_);
}

void Material_GetMaterial(X86 *c) {
    ComObj *m = this_material(c);
    uint32_t out = arg(c, 1);
    if (!m || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (m->blob.empty()) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    uint32_t want = rd32(out);
    uint32_t n = want && want < m->blob.size() ? want : (uint32_t)m->blob.size();
    if (!gm_valid(out, n)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    memcpy(gm_ptr(out), m->blob.data(), n);
    com_ret(c, D3D_OK_);
}

void Material_GetHandle(X86 *c) {
    ComObj *m = this_material(c);
    uint32_t out = arg(c, 2);
    if (!m || !out) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (!m->handle) {
        m->handle = g_next_material_handle++;
        bind_handle(m->handle, m->id);
    }
    com_out_ptr(out, m->handle);
    com_ret(c, D3D_OK_);
}

const ComMethod g_material2[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"SetMaterial", 2, Material_SetMaterial},
    {"GetMaterial", 2, Material_GetMaterial},
    {"GetHandle", 3, Material_GetHandle},
};

// ===========================================================================
// IDirect3DLight
// ===========================================================================
DX_STUB(Light_Initialize, DDERR_INVALIDOBJECT)

void Light_SetLight(X86 *c) {
    ComObj *l = this_light(c);
    uint32_t src = arg(c, 1);
    if (!l || !src || !gm_valid(src, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    uint32_t size = rd32(src);
    if (size < 8 || size > 256 || !gm_valid(src, size)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    l->blob.assign(gm_ptr(src), gm_ptr(src) + size);
    // Lighting is a property of the scene Task 7 renders; the record is kept
    // so the renderer can read it, and nothing is computed here.
    com_ret(c, D3D_OK_);
}

void Light_GetLight(X86 *c) {
    ComObj *l = this_light(c);
    uint32_t out = arg(c, 1);
    if (!l || !out || l->blob.empty()) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    uint32_t n = (uint32_t)l->blob.size();
    if (!gm_valid(out, n)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    memcpy(gm_ptr(out), l->blob.data(), n);
    com_ret(c, D3D_OK_);
}

const ComMethod g_light[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"Initialize", 2, Light_Initialize},
    {"SetLight", 2, Light_SetLight},
    {"GetLight", 2, Light_GetLight},
};

// ===========================================================================
// IDirect3DViewport2
// ===========================================================================
DX_STUB(Viewport_Initialize, DDERR_INVALIDOBJECT)

// D3DVIEWPORT and D3DVIEWPORT2 share dwSize/dwX/dwY/dwWidth/dwHeight and both
// end with dvMinZ/dvMaxZ; only the middle four values differ. Drawing needs
// neither middle, but TransformVertices maps through it, so it is kept
// verbatim with the version that stored it.
void viewport_read(ComObj *v, uint32_t a, bool v2) {
    for (int i = 0; i < 4; ++i)
        v->vp_mid[i] = rdf32(a + D3DVP_OFF_dvScaleX + 4u * (uint32_t)i);
    v->vp_v2 = v2;
    v->vp_x = rd32(a + D3DVP_OFF_dwX);
    v->vp_y = rd32(a + D3DVP_OFF_dwY);
    v->vp_w = rd32(a + D3DVP_OFF_dwWidth);
    v->vp_h = rd32(a + D3DVP_OFF_dwHeight);
    // dvMinZ and dvMaxZ sit at 0x24 and 0x28 in both record versions, and the
    // caller's span was validated to cover all 44 bytes.
    v->vp_minz = rdf32(a + D3DVP_OFF_dvMinZ);
    v->vp_maxz = rdf32(a + D3DVP_OFF_dvMaxZ);
}

void viewport_write(const ComObj *v, uint32_t a, uint32_t size) {
    gm_zero(a + 4, size - 4);
    wr32(a + D3DVP_OFF_dwX, v->vp_x);
    wr32(a + D3DVP_OFF_dwY, v->vp_y);
    wr32(a + D3DVP_OFF_dwWidth, v->vp_w);
    wr32(a + D3DVP_OFF_dwHeight, v->vp_h);
    wrf32(a + D3DVP_OFF_dvMinZ, v->vp_minz);
    wrf32(a + D3DVP_OFF_dvMaxZ, v->vp_maxz);
    for (int i = 0; i < 4; ++i)
        wrf32(a + D3DVP_OFF_dvScaleX + 4u * (uint32_t)i, v->vp_mid[i]);
    wr32(a + D3DVP_OFF_dwSize, size);
}

// D3DVIEWPORT and D3DVIEWPORT2 are both 44 bytes and share every field this
// shim reads, so one span check serves both entry points. dwSize is honoured
// when the caller sets it and the record is accepted on its span alone when it
// does not, because refusing here would block viewport setup entirely.
bool viewport_span_ok(uint32_t a) {
    if (!a || !gm_valid(a, D3DVIEWPORT2_SIZE))
        return false;
    uint32_t size = rd32(a + D3DVP_OFF_dwSize);
    if (size && size != D3DVIEWPORT_SIZE && size != D3DVIEWPORT2_SIZE) {
        log_once("d3d.vpsize",
                 "d3d: viewport record declares dwSize %u; both D3DVIEWPORT and "
                 "D3DVIEWPORT2 are %u bytes",
                 size, (uint32_t)D3DVIEWPORT2_SIZE);
        return false;
    }
    return true;
}

void viewport_get(X86 *c, uint32_t want_size) {
    ComObj *v = this_viewport(c);
    uint32_t out = arg(c, 1);
    if (!v || !viewport_span_ok(out)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    viewport_write(v, out, want_size);
    com_ret(c, D3D_OK_);
}

void viewport_set(X86 *c, bool v2) {
    ComObj *v = this_viewport(c);
    uint32_t in = arg(c, 1);
    if (!v || !viewport_span_ok(in)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    viewport_read(v, in, v2);
    LOGV("d3d: viewport %u,%u %ux%u z %.3f..%.3f", v->vp_x, v->vp_y, v->vp_w, v->vp_h,
         (double)v->vp_minz, (double)v->vp_maxz);
    com_ret(c, D3D_OK_);
}

void Viewport_GetViewport(X86 *c) {
    viewport_get(c, D3DVIEWPORT_SIZE);
}
void Viewport_SetViewport(X86 *c) {
    viewport_set(c, false);
}
void Viewport_GetViewport2(X86 *c) {
    viewport_get(c, D3DVIEWPORT2_SIZE);
}
void Viewport_SetViewport2(X86 *c) {
    viewport_set(c, true);
}

// Row-major 4x4 product out = a * b, D3D's convention (a row vector times
// the matrix). A null operand is identity.
static void mat_mul_rows(const float *a, const float *b, float *out) {
    static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    if (!a)
        a = identity;
    if (!b)
        b = identity;
    float r[16];
    for (int row = 0; row < 4; ++row)
        for (int col = 0; col < 4; ++col) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k)
                sum += a[row * 4 + k] * b[k * 4 + col];
            r[row * 4 + col] = sum;
        }
    memcpy(out, r, sizeof r);
}

// The version 1/2 pipeline's view of one viewport on one device: world *
// view * projection, and the clip volume in x/w and y/w (D3DVIEWPORT: +-dvMaxX,
// +-dvMaxY; D3DVIEWPORT2: the dvClip rectangle). z is clipped to 0..w.
struct ClipSpace {
    float m[16];
    float xmin, xmax, ymin, ymax;
};

ClipSpace clip_space_of(const float (*transform)[16], const bool *set, const ComObj *v) {
    ClipSpace cs;
    mat_mul_rows(transform && set[1] ? transform[1] : nullptr,
                 transform && set[2] ? transform[2] : nullptr, cs.m);
    mat_mul_rows(cs.m, transform && set[3] ? transform[3] : nullptr, cs.m);
    if (v && v->vp_v2) {
        cs.xmin = v->vp_mid[0];
        cs.xmax = v->vp_mid[0] + v->vp_mid[2];
        cs.ymax = v->vp_mid[1];
        cs.ymin = v->vp_mid[1] - v->vp_mid[3];
    } else {
        cs.xmax = v && v->vp_mid[2] != 0.0f ? v->vp_mid[2] : 1.0f;
        cs.ymax = v && v->vp_mid[3] != 0.0f ? v->vp_mid[3] : 1.0f;
        cs.xmin = -cs.xmax;
        cs.ymin = -cs.ymax;
    }
    return cs;
}

ClipSpace clip_space(const ComObj *dev, const ComObj *v) {
    return clip_space_of(dev ? dev->transform : nullptr, dev ? dev->transform_set : nullptr, v);
}

enum : uint32_t {
    D3DCLIP_LEFT_ = 1,
    D3DCLIP_RIGHT_ = 2,
    D3DCLIP_TOP_ = 4,
    D3DCLIP_BOTTOM_ = 8,
    D3DCLIP_FRONT_ = 0x10,
    D3DCLIP_BACK_ = 0x20,
};

// One model-space point to clip coordinates (out[4]) and its D3DCLIP_ flags.
uint32_t clip_point(const ClipSpace &cs, float x, float y, float z, float out[4]) {
    const float *m = cs.m;
    const float cx = x * m[0] + y * m[4] + z * m[8] + m[12];
    const float cy = x * m[1] + y * m[5] + z * m[9] + m[13];
    const float cz = x * m[2] + y * m[6] + z * m[10] + m[14];
    const float cw = x * m[3] + y * m[7] + z * m[11] + m[15];
    uint32_t clip = 0;
    if (cx < cs.xmin * cw)
        clip |= D3DCLIP_LEFT_;
    if (cx > cs.xmax * cw)
        clip |= D3DCLIP_RIGHT_;
    if (cy > cs.ymax * cw)
        clip |= D3DCLIP_TOP_;
    if (cy < cs.ymin * cw)
        clip |= D3DCLIP_BOTTOM_;
    if (cz < 0.0f)
        clip |= D3DCLIP_FRONT_;
    if (cz > cw)
        clip |= D3DCLIP_BACK_;
    out[0] = cx;
    out[1] = cy;
    out[2] = cz;
    out[3] = cw;
    return clip;
}

// TransformVertices(this, count, D3DTRANSFORMDATA *, flags, DWORD *offscreen)
//
// Runs vertices through the viewport's device's world, view and projection
// transforms and the viewport's screen mapping, the way the version 1/2
// pipeline does, without drawing. Retained Mode asks this of a bounding box
// to decide whether a frame is visible at all.
//
// D3DTRANSFORMDATA: dwSize, lpIn, dwInSize (stride), lpOut, dwOutSize, lpHOut
// (D3DHVERTEX: flags, hx, hy, hz), dwClip, dwClipIntersection, dwClipUnion,
// drExtent (x1, y1, x2, y2). Only x, y, z of each input are read; sx, sy, sz,
// rhw of each D3DTLVERTEX output are written. With D3DTRANSFORM_CLIPPED (1)
// the clip flags are computed against the viewport's clip volume (D3DVIEWPORT:
// +-dvMaxX, +-dvMaxY; D3DVIEWPORT2: the dvClip rectangle; 0 <= z <= w), and
// *offscreen is their intersection - nonzero when every vertex lies outside
// one plane. D3DTRANSFORM_UNCLIPPED (2) promises everything is on screen.
void Viewport_TransformVertices(X86 *c) {
    enum : uint32_t { TD_SIZE = 0x34 };
    ComObj *v = this_viewport(c);
    uint32_t count = arg(c, 1), data = arg(c, 2), flags = arg(c, 3), offscreen = arg(c, 4);
    if (!v || !data || !gm_valid(data, TD_SIZE) || count > 0x100000) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    uint32_t in = rd32(data + 4), in_stride = rd32(data + 8);
    uint32_t out = rd32(data + 0x0c), out_stride = rd32(data + 0x10);
    uint32_t hout = rd32(data + 0x14);
    if (count && (!in || in_stride < 12 || !gm_valid(in, (count - 1) * in_stride + 12) ||
                  (out && (out_stride < 16 || !gm_valid(out, (count - 1) * out_stride + 16))) ||
                  (hout && !gm_fits_n(hout, count, 16)))) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    ComObj *dev = v->vp_device ? com_get(v->vp_device) : nullptr;
    const ClipSpace cs = clip_space(dev, v);
    const bool clipped = (flags & 1u) != 0;
    uint32_t clip_and = ~0u, clip_or = 0;
    float ex0 = 0, ey0 = 0, ex1 = 0, ey1 = 0;
    bool extent = false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t a = in + i * in_stride;
        float h[4];
        uint32_t clip = clip_point(cs, rdf32(a), rdf32(a + 4), rdf32(a + 8), h);
        if (!clipped)
            clip = 0;
        const float cx = h[0], cy = h[1], cz = h[2], cw = h[3];
        clip_and &= clip;
        clip_or |= clip;
        const float rhw = cw != 0.0f ? 1.0f / cw : 0.0f;
        float sx, sy, sz;
        if (v->vp_v2) {
            const float cw2 = v->vp_mid[2] != 0.0f ? v->vp_mid[2] : 2.0f;
            const float ch2 = v->vp_mid[3] != 0.0f ? v->vp_mid[3] : 2.0f;
            sx = (float)v->vp_x + (cx * rhw - v->vp_mid[0]) * (float)v->vp_w / cw2;
            sy = (float)v->vp_y + (v->vp_mid[1] - cy * rhw) * (float)v->vp_h / ch2;
            sz = v->vp_minz + cz * rhw * (v->vp_maxz - v->vp_minz);
        } else {
            const float scale_x = v->vp_mid[0] != 0.0f ? v->vp_mid[0] : (float)v->vp_w * 0.5f;
            const float scale_y = v->vp_mid[1] != 0.0f ? v->vp_mid[1] : (float)v->vp_h * 0.5f;
            sx = (float)v->vp_x + (float)v->vp_w * 0.5f + scale_x * cx * rhw;
            sy = (float)v->vp_y + (float)v->vp_h * 0.5f - scale_y * cy * rhw;
            sz = cz * rhw;
        }
        if (out) {
            const uint32_t o = out + i * out_stride;
            wrf32(o, sx);
            wrf32(o + 4, sy);
            wrf32(o + 8, sz);
            wrf32(o + 12, rhw);
        }
        if (hout) {
            const uint32_t h = hout + i * 16;
            wr32(h, clip);
            wrf32(h + 4, cx);
            wrf32(h + 8, cy);
            wrf32(h + 12, cz);
        }
        if (cw > 0.0f) {
            if (!extent) {
                ex0 = ex1 = sx;
                ey0 = ey1 = sy;
                extent = true;
            }
            ex0 = std::min(ex0, sx);
            ex1 = std::max(ex1, sx);
            ey0 = std::min(ey0, sy);
            ey1 = std::max(ey1, sy);
        }
    }
    if (!count)
        clip_and = 0;
    wr32(data + 0x1c, clip_and);
    wr32(data + 0x20, clip_or);
    wr32(data + 0x24, (uint32_t)(int32_t)std::floor(ex0));
    wr32(data + 0x28, (uint32_t)(int32_t)std::floor(ey0));
    wr32(data + 0x2c, (uint32_t)(int32_t)std::ceil(ex1));
    wr32(data + 0x30, (uint32_t)(int32_t)std::ceil(ey1));
    if (offscreen && gm_valid(offscreen, 4))
        wr32(offscreen, clipped ? clip_and : 0);
    com_ret(c, D3D_OK_);
}
DX_STUB(Viewport_LightElements, DDERR_UNSUPPORTED)

void Viewport_SetBackground(X86 *c) {
    ComObj *v = this_viewport(c);
    if (!v) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    v->vp_background = arg(c, 1);
    com_ret(c, D3D_OK_);
}

void Viewport_GetBackground(X86 *c) {
    ComObj *v = this_viewport(c);
    uint32_t h = arg(c, 1), valid = arg(c, 2);
    if (!v) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    if (h && gm_valid(h, 4))
        wr32(h, v->vp_background);
    if (valid && gm_valid(valid, 4))
        wr32(valid, v->vp_background ? 1 : 0);
    com_ret(c, D3D_OK_);
}

// The kit clears depth itself; a surface whose contents would seed the depth
// buffer is accepted and not read.
void Viewport_SetBackgroundDepth(X86 *c) {
    if (!this_viewport(c)) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    log_once("d3d.bgdepth", "d3d: SetBackgroundDepth accepted; the depth surface is not read");
    com_ret(c, D3D_OK_);
}

void Viewport_GetBackgroundDepth(X86 *c) {
    uint32_t s = arg(c, 1), valid = arg(c, 2);
    if (s && gm_valid(s, 4))
        wr32(s, 0);
    if (valid && gm_valid(valid, 4))
        wr32(valid, 0);
    com_ret(c, D3D_OK_);
}

// Clear the requested viewport rectangles and record the operation in frame order.
// Keep the guest surface and host render target consistent for subsequent readers.
// Clear on viewport `v` with the caller's (count, rects, flags[, colour, z])
// arguments; `allowed` are the D3DCLEAR_ flags honoured, the rest dropped
// (version 7's device clears through its own viewport, stencil and all).
void viewport_clear_on(X86 *c, ComObj *v, bool explicit_values, uint32_t allowed = 0) {
    uint32_t count = arg(c, 1), rects = arg(c, 2), flags = arg(c, 3);
    if (allowed)
        flags &= allowed;
    if (!v) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    if (count > 4096 || (count && (!rects || !gm_fits_n(rects, count, 16)))) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    // The clear colour is the background material's diffuse colour. The
    // material record is the guest's own D3DMATERIAL, whose dcvDiffuse starts
    // at offset 4 as four floats; the host wants a packed ARGB.
    uint32_t color = 0;
    ComObj *m = v->vp_background ? object_for_handle(v->vp_background) : nullptr;
    if (m && m->kind == K_MATERIAL && m->blob.size() >= 20) {
        float rgba[4];
        memcpy(rgba, m->blob.data() + 4, sizeof rgba);
        auto b8 = [](float f) -> uint32_t {
            if (!(f > 0.0f))
                return 0;
            if (f >= 1.0f)
                return 255;
            return (uint32_t)(f * 255.0f + 0.5f);
        };
        color = (b8(rgba[3]) << 24) | (b8(rgba[0]) << 16) | (b8(rgba[1]) << 8) | b8(rgba[2]);
    }
    float z = 1.0f;
    if (explicit_values) {
        if (flags & ~(D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER)) {
            com_ret(c, DDERR_UNSUPPORTED); // No stencil buffer is advertised.
            return;
        }
        color = arg(c, 4);
        uint32_t bits = arg(c, 5);
        memcpy(&z, &bits, sizeof z);
    }
    // Clear is part of the frame's draw list, in its own place in the order:
    // a frame replayed later has to clear where the guest cleared, before the
    // draws the guest made after it. The rectangles are copied, because the
    // guest's array is its own the moment this returns.
    ComObj *dev = v->vp_device ? com_get(v->vp_device) : nullptr;
    HostD3DDrawSnapshot *d = (HostD3DDrawSnapshot *)ddraw_frame_alloc(
        (uint32_t)sizeof(HostD3DDrawSnapshot), (uint32_t)alignof(HostD3DDrawSnapshot));
    if (d) {
        memset(d, 0, sizeof *d);
        d->seq = ddraw_next_seq();
        d->kind = HOST_DRAW_CLEAR;
        d->clear_flags = flags;
        d->clear_color = color;
        d->clear_z = z;
        if (count) {
            int32_t *r = (int32_t *)ddraw_frame_alloc(count * 16u, 4);
            if (r) {
                // The guest's D3DRECTs as they arrived: x0, y0, x1, y1 with
                // x1 and y1 exclusive, in guest screen space.
                memcpy(r, gm_ptr(rects), (size_t)count * 16u);
                d->clear_rects = r;
                d->clear_rect_count = count;
            }
        }
        if (dev)
            fill_state(dev, d->state);
        else {
            d->state.viewport[0] = (int32_t)v->vp_x;
            d->state.viewport[1] = (int32_t)v->vp_y;
            d->state.viewport[2] = (int32_t)v->vp_w;
            d->state.viewport[3] = (int32_t)v->vp_h;
            d->state.viewport_maxz = 1.0f;
        }
        // A clear covers what it was asked to clear, and the whole viewport
        // when it was given no rectangles at all.
        if (d->clear_rect_count) {
            d->screen_min_x = d->clear_rects[0];
            d->screen_min_y = d->clear_rects[1];
            d->screen_max_x = d->clear_rects[2];
            d->screen_max_y = d->clear_rects[3];
            for (uint32_t i = 1; i < d->clear_rect_count; ++i) {
                const int32_t *q = d->clear_rects + i * 4;
                if (q[0] < d->screen_min_x)
                    d->screen_min_x = q[0];
                if (q[1] < d->screen_min_y)
                    d->screen_min_y = q[1];
                if (q[2] > d->screen_max_x)
                    d->screen_max_x = q[2];
                if (q[3] > d->screen_max_y)
                    d->screen_max_y = q[3];
            }
        } else {
            d->screen_min_x = d->state.viewport[0];
            d->screen_min_y = d->state.viewport[1];
            d->screen_max_x = d->state.viewport[0] + d->state.viewport[2];
            d->screen_max_y = d->state.viewport[1] + d->state.viewport[3];
        }
        ddraw_note_render_surface(g_render_target);
        ddraw_record_draw(d);
        // Through the same entry point as a primitive, so the CLEAR branch of
        // host_d3d_draw is live code rather than something only a future
        // compositor would exercise. The rectangles it reads are the arena's
        // copy; the guest's array is the guest's again the moment this returns.
        encode_snapshot(d);
    } else {
        // No arena, so nothing was recorded: clear straight through, reading
        // the guest's rectangles while they are still the guest's.
        host_d3d_clear(flags, count ? (const int32_t *)gm_ptr(rects) : nullptr, count, color, z);
    }
    com_ret(c, D3D_OK_);
}

void Viewport_Clear(X86 *c) {
    viewport_clear_on(c, this_viewport(c), false);
}
void Viewport_Clear2(X86 *c) {
    viewport_clear_on(c, this_viewport(c), true);
}

void Viewport_AddLight(X86 *c) {
    ComObj *v = this_viewport(c);
    uint32_t a = arg(c, 1);
    ComObj *l = a ? com_this(a, IF_D3DLIGHT) : nullptr;
    if (!v || !l) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    for (uint32_t id : v->lights)
        if (id == l->id) {
            com_ret(c, D3D_OK_);
            return;
        }
    v->lights.push_back(l->id);
    com_addref(l);
    wr32(a + COM_OFF_light_viewport, arg(c, 0));
    com_ret(c, D3D_OK_);
}

void Viewport_DeleteLight(X86 *c) {
    ComObj *v = this_viewport(c);
    uint32_t a = arg(c, 1);
    ComObj *l = a ? com_this(a, IF_D3DLIGHT) : nullptr;
    if (!v || !l) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    for (size_t i = 0; i < v->lights.size(); ++i) {
        if (v->lights[i] == l->id) {
            v->lights.erase(v->lights.begin() + (ptrdiff_t)i);
            if (rd32(a + COM_OFF_light_viewport) == arg(c, 0))
                wr32(a + COM_OFF_light_viewport, 0);
            com_release(l);
            com_ret(c, D3D_OK_);
            return;
        }
    }
    com_ret(c, DDERR_INVALIDPARAMS);
}

void Viewport_NextLight(X86 *c) {
    ComObj *v = this_viewport(c);
    uint32_t cur = arg(c, 1), out = arg(c, 2), flags = arg(c, 3);
    if (!v || !out) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    com_out_ptr(out, 0);
    // d3dtypes.h: D3DNEXT_NEXT = 1, D3DNEXT_HEAD = 2, D3DNEXT_TAIL = 4.
    size_t idx = 0;
    if (flags == 4) {
        if (v->lights.empty()) {
            com_ret(c, DDERR_NOTFOUND);
            return;
        }
        idx = v->lights.size() - 1;
    } else if (flags == 2) {
        if (v->lights.empty()) {
            com_ret(c, DDERR_NOTFOUND);
            return;
        }
        idx = 0;
    } else {
        ComObj *l = cur ? com_this(cur, IF_D3DLIGHT) : nullptr;
        if (!l) {
            com_ret(c, DDERR_INVALIDPARAMS);
            return;
        }
        size_t at = v->lights.size();
        for (size_t i = 0; i < v->lights.size(); ++i)
            if (v->lights[i] == l->id)
                at = i;
        if (at + 1 >= v->lights.size()) {
            com_ret(c, DDERR_NOTFOUND);
            return;
        }
        idx = at + 1;
    }
    ComObj *l = com_get(v->lights[idx]);
    if (!l) {
        com_ret(c, DDERR_NOTFOUND);
        return;
    }
    com_addref(l);
    com_out_ptr(out, com_view(l, IF_D3DLIGHT));
    com_ret(c, D3D_OK_);
}

const ComMethod g_viewport2[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"Initialize", 2, Viewport_Initialize},
    {"GetViewport", 2, Viewport_GetViewport},
    {"SetViewport", 2, Viewport_SetViewport},
    {"TransformVertices", 5, Viewport_TransformVertices},
    {"LightElements", 3, Viewport_LightElements},
    {"SetBackground", 2, Viewport_SetBackground},
    {"GetBackground", 3, Viewport_GetBackground},
    {"SetBackgroundDepth", 2, Viewport_SetBackgroundDepth},
    {"GetBackgroundDepth", 3, Viewport_GetBackgroundDepth},
    {"Clear", 4, Viewport_Clear},
    {"AddLight", 2, Viewport_AddLight},
    {"DeleteLight", 2, Viewport_DeleteLight},
    {"NextLight", 4, Viewport_NextLight},
    {"GetViewport2", 2, Viewport_GetViewport2},
    {"SetViewport2", 2, Viewport_SetViewport2},
};

// ===========================================================================
// IDirect3DDevice2
// ===========================================================================
void Device_GetCaps(X86 *c) {
    uint32_t hw = arg(c, 1), hel = arg(c, 2);
    if (!hw && !hel) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    // Each description is written at the size the caller declared in it.
    auto size_of = [&](uint32_t a) {
        uint32_t n = gm_valid(a, 4) ? rd32(a) : 0;
        return device_desc_size_known(n)
                   ? n
                   : (version3(c) ? D3DDEVICEDESC_SIZE : D3DDEVICEDESC_V2_SIZE);
    };
    if (hw)
        write_device_desc(hw, true, size_of(hw));
    if (hel)
        write_device_desc(hel, false, size_of(hel));
    com_ret(c, D3D_OK_);
}

void Device_SwapTextureHandles(X86 *c) {
    ComObj *a = arg(c, 1) ? com_this(arg(c, 1)) : nullptr;
    ComObj *b = arg(c, 2) ? com_this(arg(c, 2)) : nullptr;
    if (!a || !b || a->kind != K_SURFACE || b->kind != K_SURFACE) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    std::swap(a->texture_handle, b->texture_handle);
    if (a->texture_handle)
        bind_handle(a->texture_handle, a->id);
    if (b->texture_handle)
        bind_handle(b->texture_handle, b->id);
    // Each HANDLE now names a different surface's pixels. The revisions have
    // to move with it: two surfaces sitting at the same low revision would
    // otherwise have handle A re-uploaded at a revision some frame is already
    // holding for the other surface's contents, and the frame would sample the
    // wrong texture entirely.
    ddraw_before_write(a);
    ddraw_before_write(b);
    ddraw_after_write(a);
    ddraw_after_write(b);
    if (a->texture_handle)
        d3d_upload_texture(a);
    if (b->texture_handle)
        d3d_upload_texture(b);
    com_ret(c, D3D_OK_);
}

void Device_GetStats(X86 *c) {
    uint32_t out = arg(c, 1);
    if (!out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    uint32_t size = rd32(out);
    if (size >= 8 && size <= 256 && gm_valid(out, size))
        gm_zero(out + 4, size - 4);
    com_ret(c, D3D_OK_);
}

void Device_AddViewport(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t a = arg(c, 1);
    ComObj *v = a ? com_this(a, viewport_iface(c)) : nullptr;
    if (!dev || !v) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    for (uint32_t id : dev->viewports)
        if (id == v->id) {
            com_ret(c, D3D_OK_);
            return;
        }
    dev->viewports.push_back(v->id);
    v->vp_device = dev->id;
    com_addref(v);
    com_ret(c, D3D_OK_);
}

void Device_DeleteViewport(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t a = arg(c, 1);
    ComObj *v = a ? com_this(a, viewport_iface(c)) : nullptr;
    if (!dev || !v) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    for (size_t i = 0; i < dev->viewports.size(); ++i) {
        if (dev->viewports[i] == v->id) {
            dev->viewports.erase(dev->viewports.begin() + (ptrdiff_t)i);
            if (dev->current_viewport == v->id)
                dev->current_viewport = 0;
            com_release(v);
            com_ret(c, D3D_OK_);
            return;
        }
    }
    com_ret(c, DDERR_INVALIDPARAMS);
}

void Device_NextViewport(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t cur = arg(c, 1), out = arg(c, 2), flags = arg(c, 3);
    if (!dev || !out) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    com_out_ptr(out, 0);
    size_t idx;
    // d3dtypes.h: D3DNEXT_NEXT = 1, D3DNEXT_HEAD = 2, D3DNEXT_TAIL = 4.
    if (flags == 2) { // D3DNEXT_HEAD
        if (dev->viewports.empty()) {
            com_ret(c, DDERR_NOTFOUND);
            return;
        }
        idx = 0;
    } else if (flags == 4) { // D3DNEXT_TAIL
        if (dev->viewports.empty()) {
            com_ret(c, DDERR_NOTFOUND);
            return;
        }
        idx = dev->viewports.size() - 1;
    } else {
        ComObj *v = cur ? com_this(cur, viewport_iface(c)) : nullptr;
        if (!v) {
            com_ret(c, DDERR_INVALIDPARAMS);
            return;
        }
        size_t at = dev->viewports.size();
        for (size_t i = 0; i < dev->viewports.size(); ++i)
            if (dev->viewports[i] == v->id)
                at = i;
        if (at + 1 >= dev->viewports.size()) {
            com_ret(c, DDERR_NOTFOUND);
            return;
        }
        idx = at + 1;
    }
    ComObj *v = com_get(dev->viewports[idx]);
    if (!v) {
        com_ret(c, DDERR_NOTFOUND);
        return;
    }
    com_addref(v);
    com_out_ptr(out, com_view(v, viewport_iface(c)));
    com_ret(c, D3D_OK_);
}

// Offer supported texture formats through the guest callback in compatibility order.
// Stop enumeration when the callback declines another entry.
void Device_EnumTextureFormats(X86 *c) {
    uint32_t cb = arg(c, 1), ctx = arg(c, 2);
    if (!cb) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    // IDirect3DDevice2::EnumTextureFormats hands the callback a DDSURFACEDESC
    // whose pixel format is filled in.
    //
    // The list, its order and each record are Wine's: dlls/ddraw/device.c
    // enumerates B5G5R5X1, B5G5R5A1, B4G4R4A4, B5G6R5, then the 32-bit pair,
    // B2G3R3 and P8, with "FOURCC codes - Not in this version" where the
    // compressed formats would be, and dlls/ddraw/utils.c builds each
    // DDPIXELFORMAT. Order matters: a caller that takes the first acceptable
    // format gets a different one if the list is reordered, so it is kept as
    // Wine has it rather than sorted for readability.
    //
    // Wine offers each entry only when the underlying device really has it,
    // filtering the list through wined3d_check_device_format. The Wine trace
    // of the original shows what survived that filter on a real machine: six
    // formats, in order, B5G5R5X1, B5G5R5A1, B4G4R4A4, B5G6R5, B8G8R8X8 and
    // B8G8R8A8. Neither B2G3R3 nor P8 was offered, so the original never saw
    // them here and neither does this.
    //
    // The host now decodes full 32-bit texels, including alpha, so the
    // 32-bit pair is safe to expose after the original four formats.
    // No FourCC either: GetFourCCCodes reports none and CreateSurface refuses
    // one with DDERR_INVALIDPIXELFORMAT, so all three answers agree. The
    // original's only FourCC request is its 2x2 'PVRC' probe, which is meant
    // to fail.
    struct Fmt {
        uint32_t flags, bits, r, g, b, a;
    };
    const Fmt fmts[] = {
        {DDPF_RGB, 16, 0x7c00, 0x03e0, 0x001f, 0},                         // B5G5R5X1
        {DDPF_RGB | DDPF_ALPHAPIXELS, 16, 0x7c00, 0x03e0, 0x001f, 0x8000}, // B5G5R5A1
        {DDPF_RGB | DDPF_ALPHAPIXELS, 16, 0x0f00, 0x00f0, 0x000f, 0xf000}, // B4G4R4A4
        {DDPF_RGB, 16, 0xf800, 0x07e0, 0x001f, 0},                         // B5G6R5
        {DDPF_RGB, 32, 0xff0000, 0xff00, 0xff, 0},
        {DDPF_RGB | DDPF_ALPHAPIXELS, 32, 0xff0000, 0xff00, 0xff, 0xff000000},
    };
    for (const Fmt &f : fmts) {
        uint32_t d = scratch(DDSD_SIZE);
        if (!d)
            break;
        gm_zero(d, DDSD_SIZE);
        wr32(d + DDSD_OFF_dwSize, DDSD_SIZE);
        wr32(d + DDSD_OFF_dwFlags, DDSD_CAPS | DDSD_PIXELFORMAT);
        wr32(d + DDSD_OFF_ddsCaps, DDSCAPS_TEXTURE);
        uint32_t pf = d + DDSD_OFF_ddpfPixelFormat;
        wr32(pf + DDPF_OFF_dwSize, DDPF_SIZE);
        wr32(pf + DDPF_OFF_dwFlags, f.flags);
        wr32(pf + DDPF_OFF_dwRGBBitCount, f.bits);
        wr32(pf + DDPF_OFF_dwRBitMask, f.r);
        wr32(pf + DDPF_OFF_dwGBitMask, f.g);
        wr32(pf + DDPF_OFF_dwBBitMask, f.b);
        wr32(pf + DDPF_OFF_dwRGBAlphaBitMask, f.a);
        if (guest_call(c, cb, version3(c) || com_iface_of(arg(c, 0)) == IF_D3DDEVICE7 ? pf : d,
                       ctx) != DDENUMRET_OK)
            break;
    }
    com_ret(c, D3D_OK_);
}

void Device_BeginScene(X86 *c) {
    ComObj *dev = this_device(c);
    if (!dev) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    if (dev->in_scene) {
        com_ret(c, D3DERR_SCENEINSCENE);
        return;
    }
    dev->in_scene = true;
    host_d3d_begin_scene();
    com_ret(c, D3D_OK_);
}

void Device_EndScene(X86 *c) {
    ComObj *dev = this_device(c);
    if (!dev) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    if (!dev->in_scene) {
        com_ret(c, D3DERR_SCENENOTINSCENE);
        return;
    }
    dev->in_scene = false;
    host_d3d_end_scene();
    com_ret(c, D3D_OK_);
}

void Device_GetDirect3D(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t out = arg(c, 1);
    if (!dev || !out) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    // dev_d3d names the DirectDraw object the Direct3D interfaces belong to.
    ComObj *d3d = dev->dev_d3d ? com_get(dev->dev_d3d) : nullptr;
    if (!d3d) {
        com_out_ptr(out, 0);
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    com_addref(d3d);
    com_out_ptr(out, com_view(d3d, version3(c) ? IF_D3D3 : version1(c) ? IF_D3D : IF_D3D2));
    com_ret(c, D3D_OK_);
}

void Device_SetCurrentViewport(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t a = arg(c, 1);
    ComObj *v = a ? com_this(a, viewport_iface(c)) : nullptr;
    if (!dev || !v) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    // The viewport has to belong to this device, as D3D requires.
    bool owned = false;
    for (uint32_t id : dev->viewports)
        if (id == v->id)
            owned = true;
    if (!owned) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    dev->current_viewport = v->id;
    com_ret(c, D3D_OK_);
}

void Device_GetCurrentViewport(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t out = arg(c, 1);
    if (!dev || !out) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    ComObj *v = dev->current_viewport ? com_get(dev->current_viewport) : nullptr;
    if (!v) {
        com_out_ptr(out, 0);
        com_ret(c, DDERR_NOTFOUND);
        return;
    }
    com_addref(v);
    com_out_ptr(out, com_view(v, viewport_iface(c)));
    com_ret(c, D3D_OK_);
}

void Device_SetRenderTarget(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t a = arg(c, 1);
    ComObj *s = a ? com_this(a) : nullptr;
    if (!dev || !s || s->kind != K_SURFACE) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    // Retain the incoming target BEFORE releasing the outgoing one. They can be
    // the same surface, and if the device holds its last reference, releasing
    // first destroys it and everything after that - the addref, the flush, the
    // host's new pointer - is working on a dead object.
    //
    // The ordering is the whole fix: re-setting the same surface is then one
    // addref against one release, which balances itself, so there is no
    // same-surface case to special-case.
    com_addref(s);
    if (dev->render_target) {
        ComObj *old = com_get(dev->render_target);
        if (old)
            com_release(old);
    }
    dev->render_target = s->id;
    set_render_target(s);
    com_ret(c, D3D_OK_);
}

void Device_GetRenderTarget(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t out = arg(c, 1);
    if (!dev || !out) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    ComObj *s = dev->render_target ? com_get(dev->render_target) : nullptr;
    if (!s) {
        com_out_ptr(out, 0);
        com_ret(c, DDERR_NOTFOUND);
        return;
    }
    com_addref(s);
    com_out_ptr(out, com_view(s, version3(c) ? IF_DDSURFACE4 : IF_DDSURFACE));
    com_ret(c, D3D_OK_);
}

// --- Immediate mode: Begin / Vertex / Index / End.
// The vertices accumulate in guest scratch memory so the End submission looks
// exactly like a DrawPrimitive, and the host sees one command either way.
uint32_t g_im_buffer = 0;
uint32_t g_im_capacity = 0;
uint32_t g_im_count = 0;
uint32_t g_im_prim = 0, g_im_vtype = 0, g_im_stride = 0;
bool g_im_active = false;
std::vector<uint16_t> &im_indices() {
    static auto *v = new std::vector<uint16_t>();
    return *v;
}
uint32_t g_im_source = 0; // BeginIndexed's vertex array

bool im_reserve(uint32_t vertices) {
    uint32_t need = vertices * g_im_stride;
    if (g_im_capacity >= need)
        return true;
    uint32_t want = need < 4096 ? 4096 : need * 2;
    uint32_t a = heap_alloc(want, true, 16);
    if (!a)
        return false;
    if (g_im_buffer && g_im_count)
        memcpy(gm_ptr(a), gm_ptr(g_im_buffer), g_im_count * g_im_stride);
    if (g_im_buffer)
        heap_free(g_im_buffer);
    g_im_buffer = a;
    g_im_capacity = want;
    return true;
}

void Device_Begin(X86 *c) {
    ComObj *dev = this_device(c);
    if (!dev) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    g_im_prim = arg(c, 1);
    g_im_vtype = vertex_type(c, arg(c, 2));
    g_im_stride = d3d_vertex_stride(g_im_vtype);
    if (!g_im_stride) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    g_im_count = 0;
    g_im_source = 0;
    im_indices().clear();
    g_im_active = true;
    com_ret(c, D3D_OK_);
}

void Device_BeginIndexed(X86 *c) {
    ComObj *dev = this_device(c);
    if (!dev) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    g_im_prim = arg(c, 1);
    g_im_vtype = vertex_type(c, arg(c, 2));
    g_im_stride = d3d_vertex_stride(g_im_vtype);
    uint32_t verts = arg(c, 3);
    uint32_t nverts = arg(c, 4);
    if (!g_im_stride || !verts || !nverts || !gm_valid(verts, g_im_stride * nverts)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    g_im_source = verts;
    g_im_count = nverts;
    im_indices().clear();
    g_im_active = true;
    com_ret(c, D3D_OK_);
}

void Device_Vertex(X86 *c) {
    uint32_t v = arg(c, 1);
    if (!g_im_active || g_im_source) {
        com_ret(c, D3DERR_SCENENOTINSCENE);
        return;
    }
    if (!v || !gm_valid(v, g_im_stride)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (!im_reserve(g_im_count + 1)) {
        com_ret(c, DDERR_OUTOFMEMORY);
        return;
    }
    memcpy(gm_ptr(g_im_buffer + g_im_count * g_im_stride), gm_ptr(v), g_im_stride);
    ++g_im_count;
    com_ret(c, D3D_OK_);
}

void Device_Index(X86 *c) {
    if (!g_im_active) {
        com_ret(c, D3DERR_SCENENOTINSCENE);
        return;
    }
    im_indices().push_back((uint16_t)arg(c, 1));
    com_ret(c, D3D_OK_);
}

void Device_End(X86 *c) {
    ComObj *dev = this_device(c);
    if (!dev || !g_im_active) {
        com_ret(c, D3DERR_SCENENOTINSCENE);
        return;
    }
    g_im_active = false;
    uint32_t verts = g_im_source ? g_im_source : g_im_buffer;
    if (!verts || !g_im_count) {
        com_ret(c, D3D_OK_);
        return;
    }

    uint32_t idx_addr = 0, idx_count = (uint32_t)im_indices().size();
    if (idx_count) {
        // The index list has to reach the host through guest memory like every
        // other draw, so the one submit path stays the only one.
        idx_addr = heap_alloc(idx_count * 2, false, 16);
        if (!idx_addr) {
            com_ret(c, DDERR_OUTOFMEMORY);
            return;
        }
        memcpy(gm_ptr(idx_addr), im_indices().data(), idx_count * 2);
    }
    submit(c, dev, g_im_prim, g_im_vtype, verts, g_im_count, idx_addr, idx_count);
    if (idx_addr)
        heap_free(idx_addr);
    com_ret(c, D3D_OK_);
}

void Device_GetRenderState(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t type = arg(c, 1), out = arg(c, 2);
    if (!dev || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (type >= D3D_RENDERSTATE_MAX) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    wr32(out, dev->render_state[type]);
    com_ret(c, D3D_OK_);
}

void Device_SetRenderState(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t type = arg(c, 1), value = arg(c, 2);
    if (!dev) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    if (type >= D3D_RENDERSTATE_MAX) {
        log_once("d3d.rs.range", "d3d: render state %u is outside the DX6 range", type);
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    dev->render_state[type] = value;
    com_ret(c, D3D_OK_);
}

void Device_GetLightState(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t type = arg(c, 1), out = arg(c, 2);
    if (!dev || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (type >= D3D_LIGHTSTATE_MAX) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    wr32(out, dev->light_state[type]);
    com_ret(c, D3D_OK_);
}

void Device_SetLightState(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t type = arg(c, 1), value = arg(c, 2);
    if (!dev) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    if (type >= D3D_LIGHTSTATE_MAX) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    dev->light_state[type] = value;
    com_ret(c, D3D_OK_);
}

void Device_SetTransform(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t type = arg(c, 1), m = arg(c, 2);
    if (!dev || !m || !gm_valid(m, 64)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (type == 0 || type >= D3DTRANSFORMSTATE_MAX) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    for (int i = 0; i < 16; ++i)
        dev->transform[type][i] = rdf32(m + 4u * (uint32_t)i);
    dev->transform_set[type] = true;
    dev->transform_handle[type] = 0;
    com_ret(c, D3D_OK_);
}

void Device_GetTransform(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t type = arg(c, 1), m = arg(c, 2);
    if (!dev || !m || !gm_valid(m, 64)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (type == 0 || type >= D3DTRANSFORMSTATE_MAX) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    for (int i = 0; i < 16; ++i)
        wrf32(m + 4u * (uint32_t)i, dev->transform[type][i]);
    com_ret(c, D3D_OK_);
}

void Device_MultiplyTransform(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t type = arg(c, 1), m = arg(c, 2);
    if (!dev || !m || !gm_valid(m, 64)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (type == 0 || type >= D3DTRANSFORMSTATE_MAX) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    float b[16], out[16];
    for (int i = 0; i < 16; ++i)
        b[i] = rdf32(m + 4u * (uint32_t)i);
    const float *a = dev->transform[type];
    // D3D matrices are row-major and multiply as current = current * new.
    for (int r = 0; r < 4; ++r)
        for (int col = 0; col < 4; ++col) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k)
                s += a[r * 4 + k] * b[k * 4 + col];
            out[r * 4 + col] = s;
        }
    memcpy(dev->transform[type], out, sizeof out);
    dev->transform_set[type] = true;
    dev->transform_handle[type] = 0;
    com_ret(c, D3D_OK_);
}

void Device_DrawPrimitive(X86 *c) {
    ComObj *dev = this_device(c);
    if (!dev) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    uint32_t type = vertex_type(c, arg(c, 2));
    if (!d3d_vertex_stride(type)) {
        com_ret(c, DDERR_UNSUPPORTED);
        return;
    }
    submit(c, dev, arg(c, 1), type, arg(c, 3), arg(c, 4), 0, 0, arg(c, 5));
    com_ret(c, D3D_OK_);
}

void Device_DrawIndexedPrimitive(X86 *c) {
    ComObj *dev = this_device(c);
    if (!dev) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    uint32_t type = vertex_type(c, arg(c, 2));
    if (!d3d_vertex_stride(type)) {
        com_ret(c, DDERR_UNSUPPORTED);
        return;
    }
    submit(c, dev, arg(c, 1), type, arg(c, 3), arg(c, 4), arg(c, 5), arg(c, 6), arg(c, 7));
    com_ret(c, D3D_OK_);
}

void Device_SetClipStatus(X86 *c) {
    com_ret(c, D3D_OK_);
}

void Device_GetClipStatus(X86 *c) {
    uint32_t out = arg(c, 1);
    // D3DCLIPSTATUS is dwFlags, dwStatus and six D3DVALUEs: 32 bytes. Clearing
    // 36 would overwrite the dword after the caller's structure.
    if (!out || !gm_valid(out, D3DCLIPSTATUS_SIZE)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    gm_zero(out, D3DCLIPSTATUS_SIZE);
    wr32(out, D3DCLIPSTATUS_STATUS);
    com_ret(c, D3D_OK_);
}

const ComMethod g_device2[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"GetCaps", 3, Device_GetCaps},
    {"SwapTextureHandles", 3, Device_SwapTextureHandles},
    {"GetStats", 2, Device_GetStats},
    {"AddViewport", 2, Device_AddViewport},
    {"DeleteViewport", 2, Device_DeleteViewport},
    {"NextViewport", 4, Device_NextViewport},
    {"EnumTextureFormats", 3, Device_EnumTextureFormats},
    {"BeginScene", 1, Device_BeginScene},
    {"EndScene", 1, Device_EndScene},
    {"GetDirect3D", 2, Device_GetDirect3D},
    {"SetCurrentViewport", 2, Device_SetCurrentViewport},
    {"GetCurrentViewport", 2, Device_GetCurrentViewport},
    {"SetRenderTarget", 3, Device_SetRenderTarget},
    {"GetRenderTarget", 2, Device_GetRenderTarget},
    {"Begin", 4, Device_Begin},
    {"BeginIndexed", 6, Device_BeginIndexed},
    {"Vertex", 2, Device_Vertex},
    {"Index", 2, Device_Index},
    {"End", 2, Device_End},
    {"GetRenderState", 3, Device_GetRenderState},
    {"SetRenderState", 3, Device_SetRenderState},
    {"GetLightState", 3, Device_GetLightState},
    {"SetLightState", 3, Device_SetLightState},
    {"SetTransform", 3, Device_SetTransform},
    {"GetTransform", 3, Device_GetTransform},
    {"MultiplyTransform", 3, Device_MultiplyTransform},
    {"DrawPrimitive", 6, Device_DrawPrimitive},
    {"DrawIndexedPrimitive", 8, Device_DrawIndexedPrimitive},
    {"SetClipStatus", 2, Device_SetClipStatus},
    {"GetClipStatus", 2, Device_GetClipStatus},
};

// ===========================================================================
// IDirect3DDevice (version 1): execute buffers
// ===========================================================================
// Direct3D 5 games still reach the version 1 device through QueryInterface on
// their Device2 to submit execute buffers. It is the same device object; only
// CreateExecuteBuffer, Execute and the matrix handles are new.
//
// An execute buffer is a little program: PROCESSVERTICES transforms (and
// lights) a run of the buffer's vertices into numbered slots, and TRIANGLE and
// LINE instructions draw by slot. Rather than transform on the CPU, each
// PROCESSVERTICES is remembered as a group: its vertex type, where its source
// vertices sit in the buffer, and the transforms and light state in force at
// that moment. A run of triangles whose three slots all come from one group is
// then an ordinary indexed DrawPrimitive of that group's vertices under its
// state, which the host already transforms, lights and clips.

const uint32_t D3DEXECUTEDATA_SIZE = 48;
const uint32_t EB_VERTEX_SIZE = 32; // D3DVERTEX, D3DLVERTEX and D3DTLVERTEX alike

ComObj *this_execbuf(X86 *c) {
    ComObj *o = com_this_arg(c);
    return (o && o->kind == K_EXECBUF) ? o : nullptr;
}

void Device1_Initialize(X86 *c) {
    com_ret(c, this_device(c) ? D3D_OK_ : DDERR_INVALIDOBJECT);
}

// CreateExecuteBuffer(this, D3DEXECUTEBUFFERDESC *, IDirect3DExecuteBuffer **, IUnknown *)
void Device1_CreateExecuteBuffer(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t desc = arg(c, 1), out = arg(c, 2);
    if (!dev || !desc || !out || !gm_valid(desc, 20)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    com_out_ptr(out, 0);
    uint32_t flags = rd32(desc + 4), size = rd32(desc + 12), data = rd32(desc + 16);
    if (!(flags & 1) || !size) { // D3DDEB_BUFSIZE
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    ComObj *eb = com_new(K_EXECBUF);
    if ((flags & 4) && data && gm_valid(data, size)) { // D3DDEB_LPDATA: the guest's memory
        eb->buf_pixels = data;
        eb->owns_pixels = false;
    } else {
        eb->buf_pixels = heap_alloc(size, true, 16);
        eb->owns_pixels = true;
    }
    eb->buf_bytes = size;
    eb->vp_device = dev->id;
    eb->blob.assign(D3DEXECUTEDATA_SIZE, 0);
    eb->blob[0] = D3DEXECUTEDATA_SIZE;
    uint32_t view = eb->buf_pixels ? com_view(eb, IF_D3DEXECUTEBUFFER) : 0;
    if (!view) {
        com_release(eb);
        com_ret(c, E_OUTOFMEMORY);
        return;
    }
    com_out_ptr(out, view);
    com_ret(c, D3D_OK_);
}

void ExecBuf_Initialize(X86 *c) {
    com_ret(c, this_execbuf(c) ? D3D_OK_ : DDERR_INVALIDOBJECT);
}

// Lock(this, D3DEXECUTEBUFFERDESC *): hands out the buffer's memory.
void ExecBuf_Lock(X86 *c) {
    ComObj *eb = this_execbuf(c);
    uint32_t desc = arg(c, 1);
    if (!eb || !desc || !gm_valid(desc, 20)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    wr32(desc + 4, rd32(desc + 4) | 1 | 4); // D3DDEB_BUFSIZE | D3DDEB_LPDATA
    wr32(desc + 12, eb->buf_bytes);
    wr32(desc + 16, eb->buf_pixels);
    ++eb->lock_count;
    com_ret(c, D3D_OK_);
}

void ExecBuf_Unlock(X86 *c) {
    ComObj *eb = this_execbuf(c);
    if (!eb) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    if (eb->lock_count > 0)
        --eb->lock_count;
    com_ret(c, D3D_OK_);
}

void ExecBuf_SetExecuteData(X86 *c) {
    ComObj *eb = this_execbuf(c);
    uint32_t data = arg(c, 1);
    if (!eb || !data || !gm_valid(data, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    uint32_t n = std::min(rd32(data), D3DEXECUTEDATA_SIZE);
    if (!gm_valid(data, n)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    memcpy(eb->blob.data(), gm_ptr(data), n);
    com_ret(c, D3D_OK_);
}

void ExecBuf_GetExecuteData(X86 *c) {
    ComObj *eb = this_execbuf(c);
    uint32_t data = arg(c, 1);
    if (!eb || !data || !gm_valid(data, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    uint32_t n = std::min(rd32(data), D3DEXECUTEDATA_SIZE);
    if (!gm_valid(data, n)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    memcpy(gm_ptr(data), eb->blob.data(), n);
    com_ret(c, D3D_OK_);
}

DX_STUB(ExecBuf_Validate, DDERR_UNSUPPORTED)

void ExecBuf_Optimize(X86 *c) {
    com_ret(c, this_execbuf(c) ? D3D_OK_ : DDERR_INVALIDOBJECT);
}

void execbuf_destroy(ComObj *eb) {
    if (eb->owns_pixels && eb->buf_pixels)
        heap_free(eb->buf_pixels);
    eb->buf_pixels = 0;
}

const ComMethod g_execbuf[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"Initialize", 3, ExecBuf_Initialize},
    {"Lock", 2, ExecBuf_Lock},
    {"Unlock", 1, ExecBuf_Unlock},
    {"SetExecuteData", 2, ExecBuf_SetExecuteData},
    {"GetExecuteData", 2, ExecBuf_GetExecuteData},
    {"Validate", 5, ExecBuf_Validate},
    {"Optimize", 2, ExecBuf_Optimize},
};

// --- Matrix handles. Handle h is d3d_matrices[(h - 1) * 16 ..], never 0.
float *device_matrix(ComObj *dev, uint32_t h) {
    if (!h || h > dev->d3d_matrices.size() / 16)
        return nullptr;
    return &dev->d3d_matrices[(h - 1) * 16];
}

// A matrix handle's contents changed: every transform bound to it follows.
void device_matrix_changed(ComObj *dev, uint32_t h) {
    const float *m = device_matrix(dev, h);
    if (!m)
        return;
    for (uint32_t t = 1; t < D3DTRANSFORMSTATE_MAX; ++t)
        if (dev->transform_handle[t] == h)
            memcpy(dev->transform[t], m, 16 * sizeof(float));
}

void Device1_CreateMatrix(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t out = arg(c, 1);
    if (!dev || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    dev->d3d_matrices.resize(dev->d3d_matrices.size() + 16, 0.0f);
    wr32(out, (uint32_t)(dev->d3d_matrices.size() / 16));
    com_ret(c, D3D_OK_);
}

void Device1_SetMatrix(X86 *c) {
    ComObj *dev = this_device(c);
    float *m = dev ? device_matrix(dev, arg(c, 1)) : nullptr;
    uint32_t src = arg(c, 2);
    if (!m || !src || !gm_valid(src, 64)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    for (int i = 0; i < 16; ++i)
        m[i] = rdf32(src + 4u * (uint32_t)i);
    device_matrix_changed(dev, arg(c, 1));
    com_ret(c, D3D_OK_);
}

void Device1_GetMatrix(X86 *c) {
    ComObj *dev = this_device(c);
    const float *m = dev ? device_matrix(dev, arg(c, 1)) : nullptr;
    uint32_t dst = arg(c, 2);
    if (!m || !dst || !gm_valid(dst, 64)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    for (int i = 0; i < 16; ++i)
        wrf32(dst + 4u * (uint32_t)i, m[i]);
    com_ret(c, D3D_OK_);
}

// Handles stay allocated so later ones keep their numbers; the slot is zeroed.
void Device1_DeleteMatrix(X86 *c) {
    ComObj *dev = this_device(c);
    float *m = dev ? device_matrix(dev, arg(c, 1)) : nullptr;
    if (!m) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    memset(m, 0, 16 * sizeof(float));
    com_ret(c, D3D_OK_);
}

// One PROCESSVERTICES: what the host needs to draw its slots later.
struct EbGroup {
    uint32_t vtype = 0;    // D3DVT_VERTEX, D3DVT_LVERTEX or D3DVT_TLVERTEX
    uint32_t vertices = 0; // guest address of the group's first source vertex
    uint32_t dest = 0;     // first slot
    uint32_t count = 0;
    float transform[D3DTRANSFORMSTATE_MAX][16];
    bool transform_set[D3DTRANSFORMSTATE_MAX];
    uint32_t light_state[D3D_LIGHTSTATE_MAX];
};

// Per-Execute bookkeeping, reused between calls to avoid reallocating.
std::vector<EbGroup> &eb_groups() {
    static auto *v = new std::vector<EbGroup>();
    return *v;
}
std::vector<int32_t> &eb_slots() { // slot -> index into eb_groups, -1 when unset
    static auto *v = new std::vector<int32_t>();
    return *v;
}
uint32_t g_eb_indices = 0, g_eb_index_capacity = 0; // guest scratch for one batch

// Draws `n` indices (relative to the group's first vertex) under that group's
// transforms and light state; the device's own are restored afterwards.
void eb_draw(X86 *c, ComObj *dev, const EbGroup &g, uint32_t prim,
             const std::vector<uint16_t> &idx) {
    if (idx.empty())
        return;
    uint32_t bytes = (uint32_t)idx.size() * 2u;
    if (g_eb_index_capacity < bytes) {
        if (g_eb_indices)
            heap_free(g_eb_indices);
        g_eb_index_capacity = bytes < 4096 ? 4096 : bytes * 2;
        g_eb_indices = heap_alloc(g_eb_index_capacity, true, 16);
        if (!g_eb_indices) {
            g_eb_index_capacity = 0;
            return;
        }
    }
    memcpy(gm_ptr(g_eb_indices), idx.data(), bytes);
    static float saved_transform[D3DTRANSFORMSTATE_MAX][16];
    static bool saved_set[D3DTRANSFORMSTATE_MAX];
    static uint32_t saved_light[D3D_LIGHTSTATE_MAX];
    memcpy(saved_transform, dev->transform, sizeof saved_transform);
    memcpy(saved_set, dev->transform_set, sizeof saved_set);
    memcpy(saved_light, dev->light_state, sizeof saved_light);
    memcpy(dev->transform, g.transform, sizeof g.transform);
    memcpy(dev->transform_set, g.transform_set, sizeof g.transform_set);
    memcpy(dev->light_state, g.light_state, sizeof g.light_state);
    submit(c, dev, prim, g.vtype, g.vertices, g.count, g_eb_indices, (uint32_t)idx.size());
    memcpy(dev->transform, saved_transform, sizeof saved_transform);
    memcpy(dev->transform_set, saved_set, sizeof saved_set);
    memcpy(dev->light_state, saved_light, sizeof saved_light);
}

// IDirect3DDevice::Pick runs an execute buffer the way Execute does but draws
// nothing: every triangle that covers the pick point is recorded instead, as
// a D3DPICKRECORD {bOpcode, bPad, dwOffset, dvZ}. dwOffset is the byte offset
// of the triangle's D3DTRIANGLE record from the start of the instructions
// (dwInstructionOffset); Retained Mode records the same offsets as it builds
// its pick buffer and divides them back into face indices (8 bytes a record).
struct PickRecord {
    uint8_t opcode;
    uint32_t offset;
    float z;
};
struct PickState {
    bool active = false;
    float x = 0, y = 0;
    uint32_t base = 0; // the execute buffer's first byte
    const ComObj *vp = nullptr;
    std::vector<PickRecord> records;
};
PickState &pick_state() {
    static auto *p = new PickState();
    return *p;
}

// One processed vertex of group `g` in screen space (sx, sy, sz), as the
// viewport maps it; false when it is behind the eye.
bool eb_screen_vertex(const EbGroup &g, const ComObj *vp, uint32_t slot, float out[3]) {
    const uint32_t a = g.vertices + (slot - g.dest) * EB_VERTEX_SIZE;
    if (g.vtype == D3DVT_TLVERTEX) {
        out[0] = rdf32(a);
        out[1] = rdf32(a + 4);
        out[2] = rdf32(a + 8);
        return true;
    }
    const ClipSpace cs = clip_space_of(g.transform, g.transform_set, vp);
    float h[4];
    clip_point(cs, rdf32(a), rdf32(a + 4), rdf32(a + 8), h);
    if (!(h[3] > 0.0f) || !vp)
        return false;
    const float rhw = 1.0f / h[3];
    if (vp->vp_v2) {
        const float cw = vp->vp_mid[2] != 0.0f ? vp->vp_mid[2] : 2.0f;
        const float ch = vp->vp_mid[3] != 0.0f ? vp->vp_mid[3] : 2.0f;
        out[0] = (float)vp->vp_x + (h[0] * rhw - vp->vp_mid[0]) * (float)vp->vp_w / cw;
        out[1] = (float)vp->vp_y + (vp->vp_mid[1] - h[1] * rhw) * (float)vp->vp_h / ch;
    } else {
        const float sx = vp->vp_mid[0] != 0.0f ? vp->vp_mid[0] : (float)vp->vp_w * 0.5f;
        const float sy = vp->vp_mid[1] != 0.0f ? vp->vp_mid[1] : (float)vp->vp_h * 0.5f;
        out[0] = (float)vp->vp_x + (float)vp->vp_w * 0.5f + sx * h[0] * rhw;
        out[1] = (float)vp->vp_y + (float)vp->vp_h * 0.5f - sy * h[1] * rhw;
    }
    out[2] = h[2] * rhw;
    return true;
}

// Pick mode's TRIANGLE: record every triangle whose screen projection covers
// the pick point, either winding, with the depth interpolated there.
void eb_pick_triangles(uint32_t p, uint32_t size, uint32_t count) {
    PickState &ps = pick_state();
    const std::vector<int32_t> &slots = eb_slots();
    const std::vector<EbGroup> &groups = eb_groups();
    for (uint32_t k = 0; k < count; ++k) {
        const uint32_t rec = p + k * size;
        const uint16_t v[3] = {rd16(rec), rd16(rec + 2), rd16(rec + 4)};
        float s[3][3];
        bool ok = true;
        for (int i = 0; i < 3 && ok; ++i) {
            const int32_t gi = v[i] < slots.size() ? slots[v[i]] : -1;
            ok = gi >= 0 && eb_screen_vertex(groups[gi], ps.vp, v[i], s[i]);
        }
        if (!ok)
            continue;
        const float d =
            (s[1][1] - s[2][1]) * (s[0][0] - s[2][0]) + (s[2][0] - s[1][0]) * (s[0][1] - s[2][1]);
        if (d == 0.0f)
            continue;
        const float l0 =
            ((s[1][1] - s[2][1]) * (ps.x - s[2][0]) + (s[2][0] - s[1][0]) * (ps.y - s[2][1])) / d;
        const float l1 =
            ((s[2][1] - s[0][1]) * (ps.x - s[2][0]) + (s[0][0] - s[2][0]) * (ps.y - s[2][1])) / d;
        const float l2 = 1.0f - l0 - l1;
        if (l0 < 0.0f || l1 < 0.0f || l2 < 0.0f)
            continue;
        ps.records.push_back(
            {3 /* D3DOP_TRIANGLE */, rec - ps.base, l0 * s[0][2] + l1 * s[1][2] + l2 * s[2][2]});
    }
}

// TRIANGLE (3 slots per record) or LINE (2): consecutive primitives from one
// group become one indexed draw. A primitive mixing groups cannot be drawn
// under one transform; it is counted and dropped.
void eb_primitives(X86 *c, ComObj *dev, uint32_t p, uint32_t size, uint32_t count, int per,
                   uint32_t prim) {
    if (pick_state().active) {
        if (per == 3)
            eb_pick_triangles(p, size, count);
        return;
    }
    const std::vector<int32_t> &slots = eb_slots();
    const std::vector<EbGroup> &groups = eb_groups();
    std::vector<uint16_t> idx;
    int32_t cur = -1;
    static uint32_t mixed = 0;
    for (uint32_t k = 0; k < count; ++k) {
        uint32_t rec = p + k * size;
        uint16_t v[3] = {rd16(rec), rd16(rec + 2), per == 3 ? rd16(rec + 4) : (uint16_t)0};
        int32_t g = -1;
        bool ok = true;
        for (int i = 0; i < per && ok; ++i) {
            int32_t s = v[i] < slots.size() ? slots[v[i]] : -1;
            if (s < 0 || (g >= 0 && s != g))
                ok = false;
            g = s;
        }
        if (!ok) {
            if (mixed++ < 4)
                LOGW("d3d: execute-buffer primitive uses slots %u %u %u from different or "
                     "unprocessed vertex groups; dropped",
                     v[0], v[1], v[2]);
            continue;
        }
        if (g != cur) {
            if (cur >= 0)
                eb_draw(c, dev, groups[cur], prim, idx);
            idx.clear();
            cur = g;
        }
        for (int i = 0; i < per; ++i)
            idx.push_back((uint16_t)(v[i] - groups[g].dest));
    }
    if (cur >= 0)
        eb_draw(c, dev, groups[cur], prim, idx);
}

// Execute(this, IDirect3DExecuteBuffer *, IDirect3DViewport *, flags)
// PROCESSVERTICES's side effect on the execute data's D3DSTATUS (at +24 in
// the D3DEXECUTEDATA copy: dwFlags, dwStatus, drExtent). Each transformed
// vertex's clip flags are ORed into D3DSTATUS_CLIPUNION* (bits 0-11) and
// ANDed into D3DSTATUS_CLIPINTERSECTION* (bits 12-23). Retained Mode seeds
// the status with every intersection bit set and branches past a mesh's
// triangles while any survives - a mesh wholly outside one plane - so these
// bits decide whether anything is drawn. UPDATEEXTENTS grows drExtent by the
// screen rectangle of the vertices in front of the eye.
void eb_clip_status(ComObj *eb, const ComObj *dev, const ComObj *vp, uint32_t src, uint32_t n,
                    bool extents) {
    if (eb->blob.size() < 48)
        return;
    const ClipSpace cs = clip_space(dev, vp);
    uint32_t status;
    memcpy(&status, eb->blob.data() + 28, 4);
    int32_t ext[4];
    memcpy(ext, eb->blob.data() + 32, sizeof ext);
    uint32_t clip_and = 0xfffu, clip_or = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t a = src + i * EB_VERTEX_SIZE;
        float h[4];
        const uint32_t clip = clip_point(cs, rdf32(a), rdf32(a + 4), rdf32(a + 8), h);
        clip_and &= clip;
        clip_or |= clip;
        if (extents && vp && h[3] > 0.0f) {
            const float rhw = 1.0f / h[3];
            const float scale_x =
                vp->vp_mid[0] != 0.0f && !vp->vp_v2 ? vp->vp_mid[0] : (float)vp->vp_w * 0.5f;
            const float scale_y =
                vp->vp_mid[1] != 0.0f && !vp->vp_v2 ? vp->vp_mid[1] : (float)vp->vp_h * 0.5f;
            const int32_t sx =
                (int32_t)((float)vp->vp_x + (float)vp->vp_w * 0.5f + scale_x * h[0] * rhw);
            const int32_t sy =
                (int32_t)((float)vp->vp_y + (float)vp->vp_h * 0.5f - scale_y * h[1] * rhw);
            ext[0] = std::min(ext[0], sx);
            ext[1] = std::min(ext[1], sy);
            ext[2] = std::max(ext[2], sx + 1);
            ext[3] = std::max(ext[3], sy + 1);
        }
    }
    status = (status | clip_or) & ~((~clip_and & 0xfffu) << 12);
    memcpy(eb->blob.data() + 28, &status, 4);
    if (extents)
        memcpy(eb->blob.data() + 32, ext, sizeof ext);
}

void Device1_Execute(X86 *c) {
    ComObj *dev = this_device(c);
    ComObj *eb = arg(c, 1) ? com_this(arg(c, 1)) : nullptr;
    ComObj *vp = arg(c, 2) ? com_this(arg(c, 2)) : nullptr;
    if (vp && vp->kind != K_VIEWPORT)
        vp = nullptr;
    if (!dev || !eb || eb->kind != K_EXECBUF || !eb->buf_pixels) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (vp)
        dev->current_viewport = vp->id;
    const uint8_t *ed = eb->blob.data();
    auto field = [&](int i) {
        uint32_t v;
        memcpy(&v, ed + 4 * i, 4);
        return v;
    };
    const uint32_t base = eb->buf_pixels, size = eb->buf_bytes;
    const uint32_t voff = field(1), ioff = field(3), ilen = field(4);
    if (ioff > size || ilen > size - ioff || voff > size) {
        log_once("d3d.eb.range", "d3d: execute data lies outside its %u-byte buffer", size);
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    std::vector<EbGroup> &groups = eb_groups();
    std::vector<int32_t> &slots = eb_slots();
    groups.clear();
    std::fill(slots.begin(), slots.end(), -1);

    uint32_t ip = base + ioff;
    const uint32_t end = ip + ilen, vb = base + voff;
    while (ip + 4 <= end) {
        const uint8_t op = rd8(ip), bsize = rd8(ip + 1);
        const uint16_t count = rd16(ip + 2);
        const uint32_t p = ip + 4;
        uint32_t next = p + (uint32_t)bsize * count;
        if (next > end) {
            log_once("d3d.eb.trunc", "d3d: execute-buffer instruction %u runs past the buffer", op);
            break;
        }
        // The bytes each opcode reads from one record (D3DTRIANGLE, D3DMATRIXLOAD,
        // D3DSTATE, D3DPROCESSVERTICES, D3DBRANCH, ...): a record declared
        // shorter would have it read the next one, or past the buffer.
        static const uint8_t record_bytes[15] = {0, 0, 4, 8, 8, 12, 8, 8, 8, 16, 8, 0, 16, 0, 0};
        if (count && op < 15 && bsize < record_bytes[op]) {
            log_once("d3d.eb.short",
                     "d3d: execute-buffer opcode %u has %u-byte records; execution stops", op,
                     bsize);
            break;
        }
        switch (op) {
        case 1:  // D3DOP_POINT
        case 13: // D3DOP_SPAN
            log_once("d3d.eb.point", "d3d: execute-buffer points/spans are not drawn");
            break;
        case 2: // D3DOP_LINE
            eb_primitives(c, dev, p, bsize, count, 2, 2 /* D3DPT_LINELIST */);
            break;
        case 3: // D3DOP_TRIANGLE
            eb_primitives(c, dev, p, bsize, count, 3, 4 /* D3DPT_TRIANGLELIST */);
            break;
        case 4: // D3DOP_MATRIXLOAD: dest = src
            for (uint32_t k = 0; k < count; ++k) {
                float *d = device_matrix(dev, rd32(p + k * bsize));
                const float *s = device_matrix(dev, rd32(p + k * bsize + 4));
                if (d && s) {
                    memmove(d, s, 16 * sizeof(float));
                    device_matrix_changed(dev, rd32(p + k * bsize));
                }
            }
            break;
        case 5: // D3DOP_MATRIXMULTIPLY: dest = src1 * src2, row-major
            for (uint32_t k = 0; k < count; ++k) {
                float *d = device_matrix(dev, rd32(p + k * bsize));
                const float *a = device_matrix(dev, rd32(p + k * bsize + 4));
                const float *b = device_matrix(dev, rd32(p + k * bsize + 8));
                if (!d || !a || !b)
                    continue;
                float out[16];
                for (int r = 0; r < 4; ++r)
                    for (int col = 0; col < 4; ++col) {
                        float s = 0.0f;
                        for (int i = 0; i < 4; ++i)
                            s += a[r * 4 + i] * b[i * 4 + col];
                        out[r * 4 + col] = s;
                    }
                memcpy(d, out, sizeof out);
                device_matrix_changed(dev, rd32(p + k * bsize));
            }
            break;
        case 6: // D3DOP_STATETRANSFORM: transform type <- matrix handle
            for (uint32_t k = 0; k < count; ++k) {
                uint32_t type = rd32(p + k * bsize);
                const float *m = device_matrix(dev, rd32(p + k * bsize + 4));
                if (!m || type == 0 || type >= D3DTRANSFORMSTATE_MAX)
                    continue;
                memcpy(dev->transform[type], m, 16 * sizeof(float));
                dev->transform_set[type] = true;
                dev->transform_handle[type] = rd32(p + k * bsize + 4);
            }
            break;
        case 7: // D3DOP_STATELIGHT
            for (uint32_t k = 0; k < count; ++k) {
                uint32_t type = rd32(p + k * bsize);
                if (type < D3D_LIGHTSTATE_MAX)
                    dev->light_state[type] = rd32(p + k * bsize + 4);
            }
            break;
        case 8: // D3DOP_STATERENDER
            for (uint32_t k = 0; k < count; ++k) {
                uint32_t type = rd32(p + k * bsize);
                if (type < D3D_RENDERSTATE_MAX)
                    dev->render_state[type] = rd32(p + k * bsize + 4);
            }
            break;
        case 9: // D3DOP_PROCESSVERTICES
            for (uint32_t k = 0; k < count; ++k) {
                const uint32_t rec = p + k * bsize;
                const uint32_t flags = rd32(rec), start = rd16(rec + 4), dest = rd16(rec + 6);
                uint32_t n = rd32(rec + 8);
                if (dest + n > 65536)
                    n = 65536 - dest;
                const uint32_t src = vb + start * EB_VERTEX_SIZE;
                if (!n || !gm_fits_n(src, n, EB_VERTEX_SIZE) ||
                    src + n * EB_VERTEX_SIZE > base + size) {
                    log_once("d3d.eb.pv", "d3d: PROCESSVERTICES source lies outside its buffer");
                    continue;
                }
                EbGroup g;
                switch (flags & 7) {
                case 0:
                    g.vtype = D3DVT_VERTEX;
                    break; // D3DPROCESSVERTICES_TRANSFORMLIGHT
                case 1:
                    g.vtype = D3DVT_LVERTEX;
                    break; // D3DPROCESSVERTICES_TRANSFORM
                default:
                    g.vtype = D3DVT_TLVERTEX;
                    break; // D3DPROCESSVERTICES_COPY
                }
                if ((flags & 7) != 2)
                    eb_clip_status(eb, dev, vp ? vp : com_get(dev->current_viewport), src, n,
                                   (flags & 8u) != 0);
                g.vertices = src;
                g.dest = dest;
                g.count = n;
                memcpy(g.transform, dev->transform, sizeof g.transform);
                memcpy(g.transform_set, dev->transform_set, sizeof g.transform_set);
                memcpy(g.light_state, dev->light_state, sizeof g.light_state);
                groups.push_back(g);
                if (slots.size() < dest + n)
                    slots.resize(dest + n, -1);
                std::fill(slots.begin() + dest, slots.begin() + dest + n,
                          (int32_t)groups.size() - 1);
            }
            break;
        case 10: // D3DOP_TEXTURELOAD: dest texture handle <- source texture handle
            for (uint32_t k = 0; k < count; ++k) {
                ComObj *dst = object_for_handle(rd32(p + k * bsize));
                ComObj *srcobj = object_for_handle(rd32(p + k * bsize + 4));
                if (!dst || !srcobj || dst->kind != K_SURFACE || srcobj->kind != K_SURFACE)
                    continue;
                X86 t = *c;
                t.r[R_ESP] = c->r[R_ESP] - 64;
                wr32(t.r[R_ESP] + 4, com_view(dst, IF_D3DTEXTURE2));
                wr32(t.r[R_ESP] + 8, com_view(srcobj, IF_D3DTEXTURE2));
                Texture_Load(&t);
            }
            break;
        case 11: // D3DOP_EXIT
            next = end;
            break;
        case 12: { // D3DOP_BRANCHFORWARD {mask, value, negate, offset}
            const uint32_t mask = rd32(p), value = rd32(p + 4), negate = rd32(p + 8),
                           offset = rd32(p + 12);
            const bool taken = ((field(7) & mask) == value) != (negate != 0);
            // The offset counts from this instruction and may only skip forward
            // within the instructions; anything else ends execution.
            if (taken)
                next = offset >= 4 && offset <= end - ip ? ip + offset : end;
            break;
        }
        case 14: // D3DOP_SETSTATUS: the D3DSTATUS in the execute data
            if (bsize >= 24)
                memcpy(eb->blob.data() + 24, gm_ptr(p), 24);
            break;
        default:
            log_once("d3d.eb.op", "d3d: execute-buffer opcode %u is unknown; execution stops", op);
            next = end;
            break;
        }
        ip = next;
    }
    com_ret(c, D3D_OK_);
}

// Pick(this, IDirect3DExecuteBuffer *, IDirect3DViewport *, flags, D3DRECT *)
// The buffer runs as Execute runs it, with its state changes, matrices and
// branches, but its triangles are hit-tested against the rectangle's top-left
// point instead of drawn. GetPickRecords returns what was hit.
void Device1_Pick(X86 *c) {
    ComObj *vp = arg(c, 2) ? com_this(arg(c, 2)) : nullptr;
    ComObj *eb = arg(c, 1) ? com_this(arg(c, 1)) : nullptr;
    const uint32_t rect = arg(c, 4);
    PickState &ps = pick_state();
    ps.records.clear();
    if (!vp || vp->kind != K_VIEWPORT || !eb || eb->kind != K_EXECBUF || !rect ||
        !gm_valid(rect, 16)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    ps.active = true;
    ps.x = (float)(int32_t)rd32(rect);
    ps.y = (float)(int32_t)rd32(rect + 4);
    uint32_t instructions = 0; // D3DEXECUTEDATA.dwInstructionOffset
    if (eb->blob.size() >= 16)
        memcpy(&instructions, eb->blob.data() + 12, 4);
    ps.base = eb->buf_pixels + instructions;
    ps.vp = vp;
    Device1_Execute(c);
    ps.active = false;
    ps.vp = nullptr;
}

// GetPickRecords(this, DWORD *count, D3DPICKRECORD *records): the count, and
// the records when the array is given (12 bytes each).
void Device1_GetPickRecords(X86 *c) {
    const uint32_t count = arg(c, 1), out = arg(c, 2);
    const std::vector<PickRecord> &recs = pick_state().records;
    if (!count || !gm_valid(count, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (out) {
        const uint32_t n = std::min<uint32_t>(rd32(count), (uint32_t)recs.size());
        if (n && !gm_fits_n(out, n, 12)) {
            com_ret(c, DDERR_INVALIDPARAMS);
            return;
        }
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t r = out + i * 12;
            wr32(r, recs[i].opcode);
            wr32(r + 4, recs[i].offset);
            wrf32(r + 8, recs[i].z);
        }
    }
    wr32(count, (uint32_t)recs.size());
    com_ret(c, D3D_OK_);
}

const ComMethod g_device1[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"Initialize", 4, Device1_Initialize},
    {"GetCaps", 3, Device_GetCaps},
    {"SwapTextureHandles", 3, Device_SwapTextureHandles},
    {"CreateExecuteBuffer", 4, Device1_CreateExecuteBuffer},
    {"GetStats", 2, Device_GetStats},
    {"Execute", 4, Device1_Execute},
    {"AddViewport", 2, Device_AddViewport},
    {"DeleteViewport", 2, Device_DeleteViewport},
    {"NextViewport", 4, Device_NextViewport},
    {"Pick", 5, Device1_Pick},
    {"GetPickRecords", 3, Device1_GetPickRecords},
    {"EnumTextureFormats", 3, Device_EnumTextureFormats},
    {"CreateMatrix", 2, Device1_CreateMatrix},
    {"SetMatrix", 3, Device1_SetMatrix},
    {"GetMatrix", 3, Device1_GetMatrix},
    {"DeleteMatrix", 2, Device1_DeleteMatrix},
    {"BeginScene", 1, Device_BeginScene},
    {"EndScene", 1, Device_EndScene},
    {"GetDirect3D", 2, Device_GetDirect3D},
};

// IDirect3DMaterial and IDirect3DTexture: the version 2 methods with
// Initialize (and Reserve/Unreserve, Unload) in their original slots.
void Iface1_Initialize(X86 *c) {
    com_ret(c, com_this_arg(c) ? D3D_OK_ : DDERR_INVALIDOBJECT);
}

const ComMethod g_material1[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"Initialize", 2, Iface1_Initialize},
    {"SetMaterial", 2, Material_SetMaterial},
    {"GetMaterial", 2, Material_GetMaterial},
    {"GetHandle", 3, Material_GetHandle},
    {"Reserve", 1, Iface1_Initialize},
    {"Unreserve", 1, Iface1_Initialize},
};

const ComMethod g_texture1[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"Initialize", 3, Iface1_Initialize},
    {"GetHandle", 3, Texture_GetHandle},
    {"PaletteChanged", 3, Texture_PaletteChanged},
    {"Load", 2, Texture_Load},
    {"Unload", 1, Iface1_Initialize},
};

// ===========================================================================
// IDirect3D / IDirect3D2
// ===========================================================================
// The device GUIDs this Direct3D offers, in enumeration order. The HAL device
// is first because that is the one the game searches for.
struct DevEntry {
    const uint8_t *guid;
    const char *desc;
    const char *name;
    bool hardware;
};
const DevEntry g_devices[] = {
    {IID_IDirect3DHALDevice_, "Direct3D HAL", "popm hal", true},
    {IID_IDirect3DMMXDevice_, "Direct3D MMX emulation", "mmx", false},
    {IID_IDirect3DRGBDevice_, "Direct3D RGB emulation", "rgb", false},
    {IID_IDirect3DRampDevice_, "Direct3D Ramp emulation", "ramp", false},
};

bool guid_equals(uint32_t addr, const uint8_t want[16]) {
    return addr && gm_valid(addr, 16) && memcmp(gm_ptr(addr), want, 16) == 0;
}

void D3D_EnumDevices(X86 *c) {
    uint32_t cb = arg(c, 1), ctx = arg(c, 2);
    if (!cb) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    for (const DevEntry &e : g_devices) {
        // guid, description, name, hardware desc, software desc: five blocks
        // of guest memory the callback may read but not keep.
        uint32_t base = scratch(16 + 64 + 64 + 2 * D3DDEVICEDESC_SIZE);
        if (!base)
            break;
        uint32_t guid = base;
        uint32_t desc = base + 16;
        uint32_t name = base + 16 + 64;
        uint32_t hw = base + 16 + 128;
        uint32_t sw = hw + D3DDEVICEDESC_SIZE;
        const uint32_t size = version3(c)   ? D3DDEVICEDESC_SIZE
                              : version1(c) ? D3DDEVICEDESC_V1_SIZE
                                            : D3DDEVICEDESC_V2_SIZE;
        memcpy(gm_ptr(guid), e.guid, 16);
        gm_put_str(desc, e.desc, 64);
        gm_put_str(name, e.name, 64);
        write_device_desc(hw, e.hardware, size);
        write_device_desc(sw, false, size);
        uint32_t cbargs[6] = {guid, desc, name, hw, sw, ctx};
        if (guest_call(c, cb, cbargs, 6) != DDENUMRET_OK)
            break;
    }
    com_ret(c, D3D_OK_);
}

void D3D_CreateLight(X86 *c) {
    ComObj *d3d = this_d3d(c);
    uint32_t out = arg(c, 1);
    if (!d3d || !out) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    ComObj *l = com_new(K_LIGHT);
    uint32_t view = com_view(l, IF_D3DLIGHT);
    if (!view) {
        com_release(l);
        com_ret(c, E_OUTOFMEMORY);
        return;
    }
    com_out_ptr(out, view);
    com_ret(c, D3D_OK_);
}

void D3D_CreateMaterial(X86 *c) {
    ComObj *d3d = this_d3d(c);
    uint32_t out = arg(c, 1);
    if (!d3d || !out) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    ComObj *m = com_new(K_MATERIAL);
    uint32_t view = com_view(m, version3(c)   ? IF_D3DMATERIAL3
                                : version1(c) ? IF_D3DMATERIAL
                                              : IF_D3DMATERIAL2);
    if (!view) {
        com_release(m);
        com_ret(c, E_OUTOFMEMORY);
        return;
    }
    com_out_ptr(out, view);
    com_ret(c, D3D_OK_);
}

void D3D_CreateViewport(X86 *c) {
    ComObj *d3d = this_d3d(c);
    uint32_t out = arg(c, 1);
    if (!d3d || !out) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    ComObj *v = com_new(K_VIEWPORT);
    uint32_t view = com_view(v, viewport_iface(c));
    if (!view) {
        com_release(v);
        com_ret(c, E_OUTOFMEMORY);
        return;
    }
    com_out_ptr(out, view);
    com_ret(c, D3D_OK_);
}

// Match the guest device search against the exposed hardware/software descriptors.
// Validate the complete guest output record before writing the selected capabilities.
void D3D_FindDevice(X86 *c) {
    uint32_t search = arg(c, 1), result = arg(c, 2);
    if (!search || !result || !gm_valid(search, 8) || !gm_valid(result, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    // D3DFINDDEVICERESULT is a GUID and two descriptions, so its size names
    // the description size the caller's DirectX version uses.
    const uint32_t result_size = rd32(result + D3DFDR_OFF_dwSize);
    const uint32_t desc_size = (result_size - D3DFDR_OFF_ddHwDesc) / 2;
    if (rd32(search + D3DFDS_OFF_dwSize) != D3DFDS_SIZE || result_size < D3DFDR_OFF_ddHwDesc ||
        !device_desc_size_known(desc_size) || result_size != D3DFDR_OFF_ddHwDesc + 2 * desc_size ||
        !gm_valid(result, result_size)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    // The whole search record is read below, so it must all be addressable.
    if (!gm_valid(search, D3DFDS_SIZE)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    uint32_t flags = rd32(search + D3DFDS_OFF_dwFlags);
    bool want_hw = rd32(search + D3DFDS_OFF_bHardware) != 0;

    // A GUID search names one device exactly; that is what init_d3d does with
    // dwFlags = D3DFDS_GUID and IID_IDirect3DHALDevice.
    const DevEntry *found = nullptr;
    if (flags & D3DFDS_GUID) {
        uint32_t g = search + D3DFDS_OFF_guid;
        for (const DevEntry &e : g_devices)
            if (guid_equals(g, e.guid)) {
                found = &e;
                break;
            }
        // A GUID search that also constrains hardware must agree with it.
        if (found && (flags & D3DFDS_HARDWARE) && found->hardware != want_hw)
            found = nullptr;
    } else if (flags & D3DFDS_HARDWARE) {
        for (const DevEntry &e : g_devices)
            if (e.hardware == want_hw) {
                found = &e;
                break;
            }
    } else {
        found = &g_devices[0];
    }
    if (!found) {
        com_ret(c, DDERR_NOTFOUND);
        return;
    }

    gm_zero(result + 4, result_size - 4);
    memcpy(gm_ptr(result + D3DFDR_OFF_guid), found->guid, 16);
    write_device_desc(result + D3DFDR_OFF_ddHwDesc, found->hardware, desc_size);
    write_device_desc(result + D3DFDR_OFF_ddHwDesc + desc_size, false, desc_size);
    LOGV("d3d: FindDevice matched %s", found->desc);
    com_ret(c, D3D_OK_);
}

// Create a COM device on the requested surface and install version-2 render defaults.
// The device retains its render target until COM teardown releases that ownership.
void D3D_CreateDevice(X86 *c) {
    ComObj *d3d = this_d3d(c);
    uint32_t guid = arg(c, 1);
    uint32_t surf = arg(c, 2);
    uint32_t out = arg(c, 3);
    if (!d3d || !out) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    com_out_ptr(out, 0);
    ComObj *target = surf ? com_this(surf) : nullptr;
    if (!target || target->kind != K_SURFACE) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }

    bool known = false;
    for (const DevEntry &e : g_devices)
        if (guid_equals(guid, e.guid))
            known = true;
    if (!known) {
        log_once("d3d.createdevice.guid",
                 "d3d: CreateDevice for an unrecognised device GUID; refusing");
        com_ret(c, DDERR_NOTFOUND);
        return;
    }
    // A render target must be a 3D-capable surface. The game passes its back
    // buffer, created with DDSCAPS_3DDEVICE.
    if (!(target->caps & DDSCAPS_3DDEVICE)) {
        log_once("d3d.rt.no3d",
                 "d3d: CreateDevice render target lacks DDSCAPS_3DDEVICE "
                 "(caps %08x); accepting anyway",
                 target->caps);
    }

    ComObj *dev = com_new(K_D3DDEVICE);
    // A device exists from here: the frame recorder classifies a frame as
    // gameplay or menu by exactly this, and the game destroys its device to
    // play a movie.
    ddraw_note_device(1);
    dev->dev_d3d = d3d->id;
    dev->render_target = target->id;
    com_addref(target);
    set_render_target(target);
    // The defaults Wine's d3d_device_create sets, for a version 2 device.
    //
    // ZENABLE is not a constant: Wine derives it from whether the render
    // target has a Z buffer attached (d3d_device_update_depth_stencil, which
    // is a GetAttachedSurface for DDSCAPS_ZBUFFER), and the trace shows that
    // lookup happening once as the level's device is made. A device on a
    // target with no depth must start with depth testing off, or everything
    // it draws is tested against a buffer that does not exist.
    dev->render_state[D3DRENDERSTATE_ZENABLE] = target->zbuffer_obj ? 1 : 0;
    dev->render_state[D3DRENDERSTATE_ZWRITEENABLE] = 1;
    dev->render_state[D3DRENDERSTATE_ZFUNC] = 4;           // D3DCMP_LESSEQUAL
    dev->render_state[D3DRENDERSTATE_FILLMODE] = 3;        // D3DFILL_SOLID
    dev->render_state[D3DRENDERSTATE_SHADEMODE] = 2;       // D3DSHADE_GOURAUD
    dev->render_state[D3DRENDERSTATE_CULLMODE] = 3;        // D3DCULL_CCW
    dev->render_state[D3DRENDERSTATE_SRCBLEND] = 2;        // D3DBLEND_ONE
    dev->render_state[D3DRENDERSTATE_DESTBLEND] = 1;       // D3DBLEND_ZERO
    dev->render_state[D3DRENDERSTATE_ALPHAFUNC] = 8;       // D3DCMP_ALWAYS
    dev->render_state[D3DRENDERSTATE_TEXTUREMAPBLEND] = 2; // D3DTBLEND_MODULATE
    dev->render_state[D3DRENDERSTATE_TEXTUREMAG] = 1;      // D3DFILTER_NEAREST
    dev->render_state[D3DRENDERSTATE_TEXTUREMIN] = 1;
    dev->render_state[D3DRENDERSTATE_TEXTUREADDRESS] = 1; // D3DTADDRESS_WRAP
    // Wine turns these two on when the device is made rather than leaving them
    // at the API default: SPECULARENABLE for a version 2 device specifically,
    // and NORMALIZENORMALS for every version below 7. A version 1 device would
    // instead get COLORKEYENABLE, which this one must not have.
    dev->render_state[D3DRENDERSTATE_SPECULARENABLE] = 1;
    dev->render_state[D3DRENDERSTATE_NORMALIZENORMALS] = 1;

    // DX6's first texture stage defaults to modulated colour and texture alpha.
    dev->texture_stage[1] = 4;                         // COLOROP = MODULATE
    dev->texture_stage[2] = dev->texture_stage[5] = 2; // ARG1 = TEXTURE
    dev->texture_stage[3] = dev->texture_stage[6] = 1; // ARG2 = CURRENT
    dev->texture_stage[4] = 2;                         // ALPHAOP = SELECTARG1
    dev->texture_stage[12] = dev->texture_stage[13] = dev->texture_stage[14] = 1;
    dev->texture_stage[16] = dev->texture_stage[17] = 1; // point filtering
    dev->texture_stage[18] = 1;                          // no mip filtering
    uint32_t view = com_view(dev, version3(c) ? IF_D3DDEVICE3 : IF_D3DDEVICE2);
    if (!view) {
        com_release(dev);
        com_ret(c, E_OUTOFMEMORY);
        return;
    }
    com_out_ptr(out, view);
    LOGV("d3d: created a device on the %ux%ux%u surface #%u", target->width, target->height,
         target->bpp, target->id);
    com_ret(c, D3D_OK_);
}

// IDirect3D (version 1) has Initialize/CreateLight/CreateMaterial/
// CreateViewport/FindDevice and no CreateDevice. Registered for completeness:
// nothing in this EXE references IID_IDirect3D from code.
DX_STUB(D3D1_Initialize, DDERR_INVALIDOBJECT)

const ComMethod g_d3d1[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"Initialize", 2, D3D1_Initialize},
    {"EnumDevices", 3, D3D_EnumDevices},
    {"CreateLight", 3, D3D_CreateLight},
    {"CreateMaterial", 3, D3D_CreateMaterial},
    {"CreateViewport", 3, D3D_CreateViewport},
    {"FindDevice", 3, D3D_FindDevice},
};

const ComMethod g_d3d2[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"EnumDevices", 3, D3D_EnumDevices},
    {"CreateLight", 3, D3D_CreateLight},
    {"CreateMaterial", 3, D3D_CreateMaterial},
    {"CreateViewport", 3, D3D_CreateViewport},
    {"FindDevice", 3, D3D_FindDevice},
    {"CreateDevice", 4, D3D_CreateDevice},
};

// Device3 owns its bound texture. The draw recorder still uses the surface's
// stable handle and revision lease, so texture writes and releases stay coherent.
void Device3_SetTexture(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t stage = arg(c, 1), ptr = arg(c, 2);
    ComObj *tex = ptr ? com_this(ptr, IF_D3DTEXTURE2) : nullptr;
    if (!dev || stage || (ptr && (!tex || tex->kind != K_SURFACE))) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (tex) {
        com_addref(tex);
        if (!tex->texture_handle) {
            tex->texture_handle = g_next_texture_handle++;
            bind_handle(tex->texture_handle, tex->id);
            d3d_upload_texture(tex);
        }
    }
    if (ComObj *old = com_get(dev->bound_texture))
        com_release(old);
    dev->bound_texture = tex ? tex->id : 0;
    dev->render_state[D3DRENDERSTATE_TEXTUREHANDLE] = tex ? tex->texture_handle : 0;
    com_ret(c, D3D_OK_);
}
void Device3_GetTexture(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t out = arg(c, 2);
    if (!dev || arg(c, 1) || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    ComObj *tex = com_get(dev->bound_texture);
    if (tex)
        com_addref(tex);
    wr32(out, tex ? com_view(tex, IF_D3DTEXTURE2) : 0);
    com_ret(c, D3D_OK_);
}

// Translate the single texture stage to the recorder's legacy blend modes.
// Stage zero CURRENT means DIFFUSE. Unsupported combiners fail validation.
bool stage_blend(ComObj *dev) {
    const uint32_t *s = dev->texture_stage;
    bool color_mod = s[1] == 4 && s[2] == 2 && s[3] <= 1;
    bool alpha_mod = s[4] == 4 && s[5] == 2 && s[6] <= 1;
    uint32_t blend = color_mod && alpha_mod                             ? 4
                     : color_mod && s[4] == 2 && s[5] == 2              ? 2
                     : s[1] == 2 && s[2] == 2 && s[4] == 2 && s[5] == 2 ? 1
                                                                        : 0;
    if (!blend)
        return false;
    dev->render_state[D3DRENDERSTATE_TEXTUREMAPBLEND] = blend;
    return true;
}
void Device3_GetTextureStageState(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t type = arg(c, 2), out = arg(c, 3);
    if (!dev || arg(c, 1) || !type || type >= 32 || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    wr32(out, dev->texture_stage[type]);
    com_ret(c, D3D_OK_);
}
void Device3_SetTextureStageState(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t type = arg(c, 2), value = arg(c, 3);
    if (!dev || arg(c, 1) || !type || type >= 32) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    switch (type) {
    case 1:
    case 2:
    case 3:
    case 4:
    case 5:
    case 6:
        dev->texture_stage[type] = value;
        stage_blend(dev); // Calls can configure colour and alpha in either order.
        break;
    case 12:
    case 13:
    case 14: // ADDRESS, ADDRESSU, ADDRESSV
        if (value < 1 || value > 4) {
            com_ret(c, DDERR_UNSUPPORTED);
            return;
        }
        dev->texture_stage[type] = value;
        if (type == 12 || type == 13)
            dev->render_state[D3DRENDERSTATE_TEXTUREADDRESSU] = value;
        if (type == 12 || type == 14)
            dev->render_state[D3DRENDERSTATE_TEXTUREADDRESSV] = value;
        break;
    case 16:
    case 17: // MAGFILTER, MINFILTER
        if (value != 1 && value != 2) {
            com_ret(c, DDERR_UNSUPPORTED);
            return;
        }
        dev->texture_stage[type] = value;
        dev->render_state[type == 16 ? D3DRENDERSTATE_TEXTUREMAG : D3DRENDERSTATE_TEXTUREMIN] =
            value;
        break;
    case 18:
    case 19:
    case 20: // MIPFILTER, MIPMAPLODBIAS, MAXMIPLEVEL: the renderer draws the top level only
        dev->texture_stage[type] = value;
        break;
    case 11: // TEXCOORDINDEX: the advertised single coordinate set.
        if (value) {
            com_ret(c, DDERR_UNSUPPORTED);
            return;
        }
        dev->texture_stage[type] = value;
        break;
    default:
        com_ret(c, DDERR_UNSUPPORTED);
        return;
    }
    com_ret(c, D3D_OK_);
}
void Device3_ValidateDevice(X86 *c) {
    ComObj *dev = this_device(c);
    uint32_t out = arg(c, 1);
    if (!dev || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    wr32(out, 0);
    if (!stage_blend(dev)) {
        com_ret(c, DDERR_UNSUPPORTED);
        return;
    }
    wr32(out, 1);
    com_ret(c, D3D_OK_);
}
DX_STUB(Device3_DrawPrimitiveStrided, DDERR_UNSUPPORTED)
DX_STUB(Device3_DrawIndexedPrimitiveStrided, DDERR_UNSUPPORTED)
DX_STUB(Device3_DrawPrimitiveVB, DDERR_UNSUPPORTED)
DX_STUB(Device3_DrawIndexedPrimitiveVB, DDERR_UNSUPPORTED)
DX_STUB(Device3_ComputeSphereVisibility, DDERR_UNSUPPORTED)
DX_STUB(D3D3_CreateVertexBuffer, DDERR_UNSUPPORTED)
void D3D3_EnumZBufferFormats(X86 *c) {
    uint32_t cb = arg(c, 2), ctx = arg(c, 3);
    if (!this_d3d(c) || !cb) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    bool known = false;
    for (const DevEntry &e : g_devices)
        known |= guid_equals(arg(c, 1), e.guid);
    if (!known) {
        com_ret(c, DDERR_NOTFOUND);
        return;
    }
    uint32_t pf = scratch(DDPF_SIZE);
    if (!pf) {
        com_ret(c, E_OUTOFMEMORY);
        return;
    }
    wr32(pf, DDPF_SIZE);
    wr32(pf + 4, DDPF_ZBUFFER);
    wr32(pf + 12, 16);
    wr32(pf + 20, 0xffff); // dwZBitMask, not the union's stencil-bit count.
    guest_call(c, cb, pf, ctx);
    com_ret(c, D3D_OK_);
}
void D3D3_EvictManagedTextures(X86 *c) {
    // Host uploads are revision-owned and can be recreated from surface bytes.
    uploaded_revisions().clear();
    com_ret(c, this_d3d(c) ? D3D_OK_ : DDERR_INVALIDOBJECT);
}
const auto g_d3d3 = [] {
    std::array<ComMethod, 12> m{};
    std::copy(std::begin(g_d3d2), std::end(g_d3d2), m.begin());
    m[8] = {"CreateDevice", 5, D3D_CreateDevice};
    m[9] = {"CreateVertexBuffer", 5, D3D3_CreateVertexBuffer};
    m[10] = {"EnumZBufferFormats", 4, D3D3_EnumZBufferFormats};
    m[11] = {"EvictManagedTextures", 1, D3D3_EvictManagedTextures};
    return m;
}();
const auto g_viewport3 = [] {
    std::array<ComMethod, 21> m{};
    std::copy(std::begin(g_viewport2), std::end(g_viewport2), m.begin());
    m[18] = {"SetBackgroundDepth2", 2, Viewport_SetBackgroundDepth};
    m[19] = {"GetBackgroundDepth2", 3, Viewport_GetBackgroundDepth};
    m[20] = {"Clear2", 7, Viewport_Clear2};
    return m;
}();
const auto g_device3 = [] {
    std::array<ComMethod, 42> m{};
    // Device3 removes Device2's slot 4 (SwapTextureHandles).
    std::copy(g_device2, g_device2 + 4, m.begin());
    std::copy(g_device2 + 5, std::end(g_device2), m.begin() + 4);
    m[32] = {"DrawPrimitiveStrided", 6, Device3_DrawPrimitiveStrided};
    m[33] = {"DrawIndexedPrimitiveStrided", 8, Device3_DrawIndexedPrimitiveStrided};
    m[34] = {"DrawPrimitiveVB", 6, Device3_DrawPrimitiveVB};
    m[35] = {"DrawIndexedPrimitiveVB", 6, Device3_DrawIndexedPrimitiveVB};
    m[36] = {"ComputeSphereVisibility", 6, Device3_ComputeSphereVisibility};
    m[37] = {"GetTexture", 3, Device3_GetTexture};
    m[38] = {"SetTexture", 3, Device3_SetTexture};
    m[39] = {"GetTextureStageState", 4, Device3_GetTextureStageState};
    m[40] = {"SetTextureStageState", 4, Device3_SetTextureStageState};
    m[41] = {"ValidateDevice", 2, Device3_ValidateDevice};
    return m;
}();

// ===========================================================================
// Direct3D 7: IDirect3D7, IDirect3DDevice7 and IDirect3DVertexBuffer7.
//
// DirectX 7 dropped viewports, materials and lights as objects: the device
// holds one viewport, one material and an array of indexed lights, textures
// bind per stage, and every draw names a flexible vertex format (FVF). The
// recorder above speaks the three DirectX 5 vertex records, so a version 7
// draw is converted on the way in: an XYZRHW vertex becomes a D3DTLVERTEX,
// anything else a D3DLVERTEX whose colour is the vertex's own or, with
// D3DRENDERSTATE_LIGHTING on, the colour the fixed-function pipeline lights
// it to (computed here, as light_vertices does for version 2). Stage 0's
// texture and its colour and alpha operations become the texture handle and
// D3DRENDERSTATE_TEXTUREMAPBLEND; one texture stage is advertised, and a
// second stage's texture is kept but not drawn.
// ===========================================================================
static const uint8_t IID_IDirect3D7_[16] =
    IID_BYTES(0xf5049e77, 0x4861, 0x11d2, 0xa4, 0x07, 0x00, 0xa0, 0xc9, 0x06, 0x29, 0xa8);
static const uint8_t IID_IDirect3DDevice7_[16] =
    IID_BYTES(0xf5049e79, 0x4861, 0x11d2, 0xa4, 0x07, 0x00, 0xa0, 0xc9, 0x06, 0x29, 0xa8);
static const uint8_t IID_IDirect3DVertexBuffer7_[16] =
    IID_BYTES(0xf5049e7d, 0x4861, 0x11d2, 0xa4, 0x07, 0x00, 0xa0, 0xc9, 0x06, 0x29, 0xa8);
static const uint8_t IID_IDirect3DTnLHalDevice_[16] =
    IID_BYTES(0xf5049e78, 0x4861, 0x11d2, 0xa4, 0x07, 0x00, 0xa0, 0xc9, 0x06, 0x29, 0xa8);

// D3DDEVICEDESC7 (236 bytes), by offset.
enum : uint32_t {
    DD7_dwDevCaps = 0x00,
    DD7_dpcLineCaps = 0x04,
    DD7_dpcTriCaps = 0x3c,
    DD7_dwDeviceRenderBitDepth = 0x74,
    DD7_dwDeviceZBufferBitDepth = 0x78,
    DD7_dwMinTextureWidth = 0x7c,
    DD7_dwMaxTextureWidth = 0x84,
    DD7_dwMaxTextureRepeat = 0x8c,
    DD7_dwMaxTextureAspectRatio = 0x90,
    DD7_dwMaxAnisotropy = 0x94,
    DD7_dvGuardBandLeft = 0x98,
    DD7_dwFVFCaps = 0xb0,
    DD7_dwTextureOpCaps = 0xb4,
    DD7_wMaxTextureBlendStages = 0xb8,
    DD7_wMaxSimultaneousTextures = 0xba,
    DD7_dwMaxActiveLights = 0xbc,
    DD7_dvMaxVertexW = 0xc0,
    DD7_deviceGUID = 0xc4,
    DD7_dwVertexProcessingCaps = 0xd8,
    D3DDEVICEDESC7_SIZE = 236,
};
// D3DLIGHT7 and D3DMATERIAL7 sizes; D3DVIEWPORT7 is six dwords.
const uint32_t D3DLIGHT7_SIZE = 104, D3DMATERIAL7_SIZE = 68, D3DVIEWPORT7_SIZE = 24;
const uint32_t MAX_LIGHTS7 = 8;

struct Dev7Entry {
    const uint8_t *guid;
    const char *desc;
    const char *name;
    bool hardware, tnl;
};
// In the order DirectX 7 enumerates them: software first, then the HAL and
// the transform-and-lighting HAL.
const Dev7Entry g_devices7[] = {
    {IID_IDirect3DRGBDevice_, "Microsoft Direct3D RGB Software Emulation", "RGB Emulation", false,
     false},
    {IID_IDirect3DHALDevice_, "Microsoft Direct3D Hardware acceleration through Direct3D HAL",
     "Direct3D HAL", true, false},
    {IID_IDirect3DTnLHalDevice_,
     "Microsoft Direct3D Hardware Transform and Lighting acceleration capable device",
     "Direct3D T&L HAL", true, true},
};

void write_device_desc7(uint32_t a, const Dev7Entry &e) {
    gm_zero(a, D3DDEVICEDESC7_SIZE);
    uint32_t caps = e.hardware ? DEV_CAPS : (DEV_CAPS & ~0x00080000u);
    if (e.tnl)
        caps |= 0x00010000u; // D3DDEVCAPS_HWTRANSFORMANDLIGHT
    wr32(a + DD7_dwDevCaps, caps);
    // D3DPRIMCAPS records here have no dwSize of their own to honour, but
    // write_primcaps sets it; the layout is the same.
    write_primcaps(a + DD7_dpcLineCaps);
    write_primcaps(a + DD7_dpcTriCaps);
    wr32(a + DD7_dwDeviceRenderBitDepth, 0x00000500u);  // DDBD_16 | DDBD_32
    wr32(a + DD7_dwDeviceZBufferBitDepth, 0x00000600u); // DDBD_16 | DDBD_24
    wr32(a + DD7_dwMinTextureWidth, 1);
    wr32(a + DD7_dwMinTextureWidth + 4, 1);
    wr32(a + DD7_dwMaxTextureWidth, 2048);
    wr32(a + DD7_dwMaxTextureWidth + 4, 2048);
    wr32(a + DD7_dwMaxTextureRepeat, 2048);
    wr32(a + DD7_dwMaxTextureAspectRatio, 2048);
    wr32(a + DD7_dwMaxAnisotropy, 1);
    wrf32(a + DD7_dvGuardBandLeft, -32768.0f);
    wrf32(a + DD7_dvGuardBandLeft + 4, -32768.0f);
    wrf32(a + DD7_dvGuardBandLeft + 8, 32768.0f);
    wrf32(a + DD7_dvGuardBandLeft + 12, 32768.0f);
    wr32(a + DD7_dwFVFCaps, 8); // eight texture coordinate sets in a vertex
    // DISABLE, SELECTARG1/2, MODULATE(2X, 4X), ADD: what stage 0 maps onto.
    wr32(a + DD7_dwTextureOpCaps, 0x0000007fu);
    wr16(a + DD7_wMaxTextureBlendStages, 1);
    wr16(a + DD7_wMaxSimultaneousTextures, 1);
    wr32(a + DD7_dwMaxActiveLights, MAX_LIGHTS7);
    wrf32(a + DD7_dvMaxVertexW, 1.0e10f);
    memcpy(gm_ptr(a + DD7_deviceGUID), e.guid, 16);
    // TEXGEN | MATERIALSOURCE7 | VERTEXFOG | DIRECTIONALLIGHTS | POSITIONALLIGHTS
    wr32(a + DD7_dwVertexProcessingCaps, e.tnl ? 0x0000001fu : 0);
}

ComObj *this_vb7(X86 *c) {
    ComObj *o = com_this_arg(c);
    return (o && o->kind == K_D3DVB7) ? o : nullptr;
}

// --- The flexible vertex format.
struct FvfLayout {
    uint32_t stride = 0;
    bool rhw = false;
    int32_t normal = -1, diffuse = -1, specular = -1;
    uint32_t tex_count = 0;
    int32_t tex[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
};
bool fvf_layout(uint32_t fvf, FvfLayout &l) {
    uint32_t off = 0;
    switch (fvf & 0x00e) {
    case 0x002:
        off = 12;
        break; // XYZ
    case 0x004:
        off = 16;
        l.rhw = true;
        break; // XYZRHW
    case 0x006:
        off = 16;
        break; // XYZB1..XYZB5: blend weights, not applied
    case 0x008:
        off = 20;
        break;
    case 0x00a:
        off = 24;
        break;
    case 0x00c:
        off = 28;
        break;
    case 0x00e:
        off = 32;
        break;
    default:
        return false;
    }
    if (fvf & 0x010) {
        l.normal = (int32_t)off;
        off += 12;
    }
    if (fvf & 0x020)
        off += 4; // D3DFVF_RESERVED1 (D3DLVERTEX's reserved dword)
    if (fvf & 0x040) {
        l.diffuse = (int32_t)off;
        off += 4;
    }
    if (fvf & 0x080) {
        l.specular = (int32_t)off;
        off += 4;
    }
    l.tex_count = (fvf >> 8) & 0xf;
    if (l.tex_count > 8)
        return false;
    for (uint32_t i = 0; i < l.tex_count; ++i) {
        static const uint32_t floats[4] = {2, 3, 4, 1}; // D3DFVF_TEXCOORDSIZEn
        l.tex[i] = (int32_t)off;
        off += 4 * floats[(fvf >> (16 + 2 * i)) & 3];
    }
    l.stride = off;
    return true;
}

// Where each element of vertex i lives: one base and stride per element,
// which describes an interleaved buffer and DrawPrimitiveStrided alike.
struct VertexSource {
    uint32_t pos = 0, pos_stride = 0;
    uint32_t normal = 0, normal_stride = 0;
    uint32_t diffuse = 0, diffuse_stride = 0;
    uint32_t specular = 0, specular_stride = 0;
    uint32_t tex = 0, tex_stride = 0;
    bool rhw = false, has_normal = false, has_diffuse = false, has_specular = false,
         has_tex = false;
};
// An interleaved source for `count` vertices in `fvf` at `base`.
bool interleaved_source(uint32_t fvf, uint32_t base, uint32_t count, uint32_t tex_set,
                        VertexSource &s) {
    FvfLayout l;
    if (!fvf_layout(fvf, l) || !base || !count || !gm_fits_n(base, count, l.stride))
        return false;
    s.rhw = l.rhw;
    s.pos = base;
    s.pos_stride = s.normal_stride = s.diffuse_stride = s.specular_stride = s.tex_stride = l.stride;
    s.has_normal = l.normal >= 0;
    s.normal = base + (uint32_t)std::max(l.normal, 0);
    s.has_diffuse = l.diffuse >= 0;
    s.diffuse = base + (uint32_t)std::max(l.diffuse, 0);
    s.has_specular = l.specular >= 0;
    s.specular = base + (uint32_t)std::max(l.specular, 0);
    s.has_tex = tex_set < l.tex_count;
    s.tex = s.has_tex ? base + (uint32_t)l.tex[tex_set] : 0;
    return true;
}

// The converted vertices live in guest memory, so the recorder copies them as
// it copies any draw's.
uint32_t g_conv7 = 0, g_conv7_size = 0;
uint32_t conv7_buffer(uint32_t bytes) {
    if (g_conv7_size < bytes) {
        if (g_conv7)
            heap_free(g_conv7);
        uint32_t want = std::max(bytes, 64u * 1024u);
        g_conv7 = heap_alloc(want, false, 16);
        g_conv7_size = g_conv7 ? want : 0;
    }
    return g_conv7_size >= bytes ? g_conv7 : 0;
}

// A world-space position's depth in eye space, for vertex fog.
float wp_eye_z(float x, float y, float z, const float *w, const float *v) {
    float wx = x * w[0] + y * w[4] + z * w[8] + w[12];
    float wy = x * w[1] + y * w[5] + z * w[9] + w[13];
    float wz = x * w[2] + y * w[6] + z * w[10] + w[14];
    return wx * v[2] + wy * v[6] + wz * v[10] + v[14];
}

uint32_t pack_color(const float *rgb, float a) {
    auto b = [](float v) { return (uint32_t)std::clamp((int)std::lround(v * 255.0f), 0, 255); };
    return b(a) << 24 | b(rgb[0]) << 16 | b(rgb[1]) << 8 | b(rgb[2]);
}
void unpack_color(uint32_t c, float *rgba) {
    rgba[0] = ((c >> 16) & 255) / 255.0f;
    rgba[1] = ((c >> 8) & 255) / 255.0f;
    rgba[2] = (c & 255) / 255.0f;
    rgba[3] = (c >> 24) / 255.0f;
}

// Render states this file reads by number.
enum : uint32_t {
    RS7_TEXTUREHANDLE = 1,
    RS7_TEXTUREMAPBLEND = 21,
    RS7_FOGENABLE = 28,
    RS7_SPECULARENABLE = 29,
    RS7_FOGTABLEMODE = 35,
    RS7_FOGSTART = 36,
    RS7_FOGEND = 37,
    RS7_FOGDENSITY = 38,
    RS7_TEXTUREFACTOR = 60,
    RS7_LIGHTING = 137,
    RS7_AMBIENT = 139,
    RS7_FOGVERTEXMODE = 140,
    RS7_COLORVERTEX = 141,
    RS7_DIFFUSEMATERIALSOURCE = 145,
    RS7_SPECULARMATERIALSOURCE = 146,
    RS7_AMBIENTMATERIALSOURCE = 147,
    RS7_EMISSIVEMATERIALSOURCE = 148,
};

// Stage 0's colour and alpha operations, read as the DirectX 5 blend the
// renderer draws: whether the draw samples its texture, the blend, and
// whether the non-texture argument is the texture factor rather than the
// vertex colour.
struct Stage0 {
    bool textured;
    uint32_t blend;
    bool tfactor;
};
Stage0 stage0_blend(const ComObj *dev) {
    const uint32_t *s = dev->texture_stage;
    const uint32_t op = s[1], a1 = s[2] & 0xf, a2 = s[3] & 0xf;
    const uint32_t aop = s[4], aa1 = s[5] & 0xf, aa2 = s[6] & 0xf;
    const uint32_t TEX = 2, TFACTOR = 3;
    auto selects = [](uint32_t o, uint32_t x1, uint32_t x2, uint32_t what) {
        if (o == 2)
            return x1 == what;
        if (o == 3)
            return x2 == what;
        return o >= 4 && (x1 == what || x2 == what);
    };
    auto other = [](uint32_t o, uint32_t x1, uint32_t x2, uint32_t tex) {
        if (o == 2)
            return x1;
        if (o == 3)
            return x2;
        return x1 == tex ? x2 : x1;
    };
    Stage0 r{false, 2, false};
    const bool color_tex = op != 1 && selects(op, a1, a2, TEX);
    const bool alpha_tex = aop != 1 && selects(aop, aa1, aa2, TEX);
    const bool tex_bound = dev->bound_texture != 0;
    r.tfactor = op != 1 && other(op, a1, a2, TEX) == TFACTOR;
    if (!tex_bound || (!color_tex && !alpha_tex))
        return r;
    r.textured = true;
    const bool color_only_tex = (op == 2 && a1 == TEX) || (op == 3 && a2 == TEX);
    const bool alpha_only_tex = (aop == 2 && aa1 == TEX) || (aop == 3 && aa2 == TEX);
    const bool alpha_mod = aop >= 4 && aop <= 6 && alpha_tex;
    if (!color_tex) // texture alpha only: approximated as modulate
        r.blend = 2;
    else if (color_only_tex)
        r.blend = alpha_tex ? 1 : 5; // DECAL / COPY-with-vertex-alpha
    else if (op == 7)
        r.blend = 8; // ADD
    else if (op >= 12 && op <= 16)
        r.blend = 3; // the BLEND*ALPHA family: DECALALPHA
    else
        r.blend = alpha_mod ? 4 : (alpha_only_tex ? 2 : 2); // MODULATE(ALPHA)
    return r;
}

// The lights the device has enabled, in world space.
struct Light7 {
    uint32_t type;
    float diffuse[3], ambient[3], pos[3], dir[3], range, falloff, att[3], cos_theta, cos_phi;
};
std::vector<Light7> enabled_lights7(const ComObj *dev) {
    std::vector<Light7> out;
    for (size_t i = 0; i < dev->lights7.size(); ++i) {
        if (i >= dev->lights7_on.size() || !dev->lights7_on[i] ||
            dev->lights7[i].size() < D3DLIGHT7_SIZE)
            continue;
        const uint8_t *b = dev->lights7[i].data();
        Light7 l{};
        l.type = rd32_host(b);
        for (int k = 0; k < 3; ++k) {
            l.diffuse[k] = f32_at(b, 4 + 4 * k);
            l.ambient[k] = f32_at(b, 36 + 4 * k);
            l.pos[k] = f32_at(b, 52 + 4 * k);
            l.dir[k] = f32_at(b, 64 + 4 * k);
            l.att[k] = f32_at(b, 84 + 4 * k);
        }
        l.range = f32_at(b, 76);
        l.falloff = f32_at(b, 80);
        l.cos_theta = std::cos(f32_at(b, 96) * 0.5f);
        l.cos_phi = std::cos(f32_at(b, 100) * 0.5f);
        float dl = std::sqrt(l.dir[0] * l.dir[0] + l.dir[1] * l.dir[1] + l.dir[2] * l.dir[2]);
        if (dl > 0)
            for (float &e : l.dir)
                e /= dl;
        out.push_back(l);
    }
    return out;
}

// Convert `count` vertices to D3DLVERTEX or D3DTLVERTEX records in the
// conversion buffer. Returns the record type, or 0 when nothing can be drawn.
uint32_t convert7(ComObj *dev, const VertexSource &src, uint32_t count, uint32_t *out_addr) {
    const uint32_t out = conv7_buffer(count * 32u);
    if (!out)
        return 0;
    *out_addr = out;
    const uint32_t *rs = dev->render_state;
    const bool lighting = !src.rhw && rs[RS7_LIGHTING];
    const bool spec_on = rs[RS7_SPECULARENABLE] != 0;
    const Stage0 st = stage0_blend(dev);
    // Vertex fog, as the T&L pipeline computes it for untransformed vertices
    // when no table fog is asked for: the factor rides in specular alpha.
    const bool vfog =
        !src.rhw && rs[RS7_FOGENABLE] && !rs[RS7_FOGTABLEMODE] && rs[RS7_FOGVERTEXMODE];
    float fstart, fend, fdens;
    memcpy(&fstart, &rs[RS7_FOGSTART], 4);
    memcpy(&fend, &rs[RS7_FOGEND], 4);
    memcpy(&fdens, &rs[RS7_FOGDENSITY], 4);
    static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const float *w = dev->transform_set[1] ? dev->transform[1] : identity;
    const float *vw = dev->transform_set[2] ? dev->transform[2] : identity;

    std::vector<Light7> lights;
    float mat[4][4] = {{0}}; // diffuse, ambient, specular, emissive
    float amb[4];
    unpack_color(rs[RS7_AMBIENT], amb);
    if (lighting) {
        lights = enabled_lights7(dev);
        if (dev->material7.size() >= D3DMATERIAL7_SIZE)
            for (int m = 0; m < 4; ++m)
                for (int k = 0; k < 4; ++k)
                    mat[m][k] = f32_at(dev->material7.data(), (uint32_t)(16 * m + 4 * k));
    }
    const bool colorvertex = rs[RS7_COLORVERTEX] != 0;
    float tf[4];
    unpack_color(rs[RS7_TEXTUREFACTOR], tf);

    for (uint32_t i = 0; i < count; ++i) {
        uint8_t *o = gm_ptr(out + i * 32u);
        const uint32_t p = src.pos + i * src.pos_stride;
        float x = rdf32(p), y = rdf32(p + 4), z = rdf32(p + 8);
        uint32_t dcol = src.has_diffuse ? rd32(src.diffuse + i * src.diffuse_stride) : 0xffffffffu;
        uint32_t scol = src.has_specular ? rd32(src.specular + i * src.specular_stride) : 0;
        float tu = 0, tv = 0;
        if (src.has_tex) {
            tu = rdf32(src.tex + i * src.tex_stride);
            tv = rdf32(src.tex + i * src.tex_stride + 4);
        }
        uint32_t color = dcol, spec = spec_on ? scol : (scol & 0xff000000u);
        if (lighting) {
            float vd[4], vs[4];
            unpack_color(dcol, vd);
            unpack_color(scol, vs);
            // D3DMCS_MATERIAL 0, COLOR1 1, COLOR2 2: where each material
            // colour comes from, when the vertex carries colours at all.
            auto source = [&](uint32_t which, int m, float *outc) {
                uint32_t sel = colorvertex ? rs[which] : 0;
                const float *from = sel == 1 && src.has_diffuse    ? vd
                                    : sel == 2 && src.has_specular ? vs
                                                                   : mat[m];
                memcpy(outc, from, 16);
            };
            float md[4], ma[4], me[4];
            source(RS7_DIFFUSEMATERIALSOURCE, 0, md);
            source(RS7_AMBIENTMATERIALSOURCE, 1, ma);
            source(RS7_EMISSIVEMATERIALSOURCE, 3, me);
            float wp[3] = {x * w[0] + y * w[4] + z * w[8] + w[12],
                           x * w[1] + y * w[5] + z * w[9] + w[13],
                           x * w[2] + y * w[6] + z * w[10] + w[14]};
            float wn[3] = {0, 0, 0};
            if (src.has_normal) {
                const uint32_t n = src.normal + i * src.normal_stride;
                float nx = rdf32(n), ny = rdf32(n + 4), nz = rdf32(n + 8);
                wn[0] = nx * w[0] + ny * w[4] + nz * w[8];
                wn[1] = nx * w[1] + ny * w[5] + nz * w[9];
                wn[2] = nx * w[2] + ny * w[6] + nz * w[10];
                float len = std::sqrt(wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2]);
                if (len > 0)
                    for (float &e : wn)
                        e /= len;
            }
            float rgb[3];
            for (int k = 0; k < 3; ++k)
                rgb[k] = me[k] + amb[k] * ma[k];
            for (const Light7 &l : lights) {
                float lv[3], att = 1.0f;
                if (l.type == 3) { // DIRECTIONAL
                    for (int k = 0; k < 3; ++k)
                        lv[k] = -l.dir[k];
                } else {
                    for (int k = 0; k < 3; ++k)
                        lv[k] = l.pos[k] - wp[k];
                    float d = std::sqrt(lv[0] * lv[0] + lv[1] * lv[1] + lv[2] * lv[2]);
                    if (l.range > 0 && d > l.range)
                        continue;
                    float q = l.att[0] + l.att[1] * d + l.att[2] * d * d;
                    att = q > 0 ? 1.0f / q : 1.0f;
                    if (d > 0)
                        for (float &e : lv)
                            e /= d;
                    if (l.type == 2) { // SPOT
                        float rho = -(lv[0] * l.dir[0] + lv[1] * l.dir[1] + lv[2] * l.dir[2]);
                        if (rho <= l.cos_phi)
                            att = 0;
                        else if (rho < l.cos_theta && l.cos_theta > l.cos_phi)
                            att *= std::pow((rho - l.cos_phi) / (l.cos_theta - l.cos_phi),
                                            l.falloff > 0 ? l.falloff : 1.0f);
                    }
                }
                for (int k = 0; k < 3; ++k)
                    rgb[k] += l.ambient[k] * ma[k] * att;
                float dot = wn[0] * lv[0] + wn[1] * lv[1] + wn[2] * lv[2];
                if (dot > 0)
                    for (int k = 0; k < 3; ++k)
                        rgb[k] += l.diffuse[k] * md[k] * dot * att;
            }
            color = pack_color(rgb, md[3]);
        }
        if (st.tfactor)
            color = rs[RS7_TEXTUREFACTOR];
        if (vfog) {
            float ez = wp_eye_z(x, y, z, w, vw);
            float f = 1.0f;
            switch (rs[RS7_FOGVERTEXMODE]) {
            case 1:
                f = std::exp(-fdens * ez);
                break;
            case 2:
                f = std::exp(-(fdens * ez) * (fdens * ez));
                break;
            default:
                f = fend != fstart ? (fend - ez) / (fend - fstart) : 1.0f;
                break;
            }
            uint32_t fa = (uint32_t)std::clamp((int)std::lround(f * 255.0f), 0, 255);
            spec = (spec & 0x00ffffffu) | fa << 24;
        }
        float rec[8];
        rec[0] = x;
        rec[1] = y;
        rec[2] = z;
        if (src.rhw) {
            rec[3] = rdf32(p + 12);
        } else {
            rec[3] = 0.0f;
        }
        memcpy(&rec[4], &color, 4);
        memcpy(&rec[5], &spec, 4);
        rec[6] = tu;
        rec[7] = tv;
        memcpy(o, rec, 32);
    }
    // The texture the draw samples and how, from stage 0.
    dev->render_state[RS7_TEXTUREHANDLE] = 0;
    if (st.textured)
        if (ComObj *t = com_get(dev->bound_texture))
            dev->render_state[RS7_TEXTUREHANDLE] = t->texture_handle;
    dev->render_state[RS7_TEXTUREMAPBLEND] = st.blend;
    return src.rhw ? D3DVT_TLVERTEX : D3DVT_LVERTEX;
}

ComObj *device7(X86 *c) {
    ComObj *d = this_device(c);
    return d && d->device7 ? d : nullptr;
}

// The texture coordinate set stage 0 reads.
uint32_t tex_set7(const ComObj *dev) {
    return dev->texture_stage[11] & 0xffffu;
}

// One draw from a vertex source: indices (16-bit) are relative to the source.
void draw7(X86 *c, ComObj *dev, uint32_t prim, const VertexSource &src, uint32_t count,
           uint32_t indices, uint32_t icount, uint32_t flags) {
    uint32_t conv = 0;
    uint32_t type = convert7(dev, src, count, &conv);
    if (!type)
        return;
    submit(c, dev, prim, type, conv, count, indices, icount, flags);
}

void Device7_DrawPrimitive(X86 *c) {
    ComObj *dev = device7(c);
    VertexSource s;
    if (!dev || !interleaved_source(arg(c, 2), arg(c, 3), arg(c, 4), tex_set7(dev), s)) {
        com_ret(c, dev ? D3D_OK_ : DDERR_INVALIDOBJECT);
        return;
    }
    draw7(c, dev, arg(c, 1), s, arg(c, 4), 0, 0, arg(c, 5));
    com_ret(c, D3D_OK_);
}
void Device7_DrawIndexedPrimitive(X86 *c) {
    ComObj *dev = device7(c);
    VertexSource s;
    if (!dev || !interleaved_source(arg(c, 2), arg(c, 3), arg(c, 4), tex_set7(dev), s)) {
        com_ret(c, dev ? D3D_OK_ : DDERR_INVALIDOBJECT);
        return;
    }
    draw7(c, dev, arg(c, 1), s, arg(c, 4), arg(c, 5), arg(c, 6), arg(c, 7));
    com_ret(c, D3D_OK_);
}

// D3DDRAWPRIMITIVESTRIDEDDATA: position, normal, diffuse, specular and eight
// texture coordinate sets, each a (pointer, stride) pair.
bool strided_source(uint32_t fvf, uint32_t data, uint32_t count, uint32_t tex_set,
                    VertexSource &s) {
    FvfLayout l;
    if (!fvf_layout(fvf, l) || !data || !gm_valid(data, 12 * 8) || !count)
        return false;
    auto el = [&](uint32_t k, uint32_t &ptr, uint32_t &stride) {
        ptr = rd32(data + 8 * k);
        stride = rd32(data + 8 * k + 4);
    };
    s.rhw = l.rhw;
    el(0, s.pos, s.pos_stride);
    s.has_normal = l.normal >= 0;
    if (s.has_normal)
        el(1, s.normal, s.normal_stride);
    s.has_diffuse = l.diffuse >= 0;
    if (s.has_diffuse)
        el(2, s.diffuse, s.diffuse_stride);
    s.has_specular = l.specular >= 0;
    if (s.has_specular)
        el(3, s.specular, s.specular_stride);
    s.has_tex = tex_set < l.tex_count;
    if (s.has_tex)
        el(4 + tex_set, s.tex, s.tex_stride);
    // Every element must lie in guest memory for every vertex.
    auto fits = [&](bool has, uint32_t p, uint32_t st, uint32_t bytes) {
        return !has || (p && gm_valid(p, (count - 1) * st + bytes));
    };
    return fits(true, s.pos, s.pos_stride, 12) &&
           fits(s.has_normal, s.normal, s.normal_stride, 12) &&
           fits(s.has_diffuse, s.diffuse, s.diffuse_stride, 4) &&
           fits(s.has_specular, s.specular, s.specular_stride, 4) &&
           fits(s.has_tex, s.tex, s.tex_stride, 8);
}
void Device7_DrawPrimitiveStrided(X86 *c) {
    ComObj *dev = device7(c);
    VertexSource s;
    if (!dev || !strided_source(arg(c, 2), arg(c, 3), arg(c, 4), tex_set7(dev), s)) {
        com_ret(c, dev ? D3D_OK_ : DDERR_INVALIDOBJECT);
        return;
    }
    draw7(c, dev, arg(c, 1), s, arg(c, 4), 0, 0, arg(c, 5));
    com_ret(c, D3D_OK_);
}
void Device7_DrawIndexedPrimitiveStrided(X86 *c) {
    ComObj *dev = device7(c);
    VertexSource s;
    if (!dev || !strided_source(arg(c, 2), arg(c, 3), arg(c, 4), tex_set7(dev), s)) {
        com_ret(c, dev ? D3D_OK_ : DDERR_INVALIDOBJECT);
        return;
    }
    draw7(c, dev, arg(c, 1), s, arg(c, 4), arg(c, 5), arg(c, 6), arg(c, 7));
    com_ret(c, D3D_OK_);
}
// The vertices [start, start + count) of a vertex buffer.
bool vb_source(ComObj *dev, uint32_t vbp, uint32_t start, uint32_t count, VertexSource &s) {
    ComObj *vb = vbp ? com_this(vbp) : nullptr;
    if (!vb || vb->kind != K_D3DVB7 || !count || start > vb->vb_count ||
        count > vb->vb_count - start)
        return false;
    return interleaved_source(vb->vb_fvf, vb->vb_mem + start * vb->vb_stride, count, tex_set7(dev),
                              s);
}
void Device7_DrawPrimitiveVB(X86 *c) {
    ComObj *dev = device7(c);
    VertexSource s;
    if (!dev || !vb_source(dev, arg(c, 2), arg(c, 3), arg(c, 4), s)) {
        com_ret(c, dev ? D3D_OK_ : DDERR_INVALIDOBJECT);
        return;
    }
    draw7(c, dev, arg(c, 1), s, arg(c, 4), 0, 0, arg(c, 5));
    com_ret(c, D3D_OK_);
}
void Device7_DrawIndexedPrimitiveVB(X86 *c) {
    ComObj *dev = device7(c);
    VertexSource s;
    if (!dev || !vb_source(dev, arg(c, 2), arg(c, 3), arg(c, 4), s)) {
        com_ret(c, dev ? D3D_OK_ : DDERR_INVALIDOBJECT);
        return;
    }
    draw7(c, dev, arg(c, 1), s, arg(c, 4), arg(c, 5), arg(c, 6), arg(c, 7));
    com_ret(c, D3D_OK_);
}

// Every sphere is reported inside every plane: the renderer clips what the
// game does not cull.
void Device7_ComputeSphereVisibility(X86 *c) {
    uint32_t n = arg(c, 3), out = arg(c, 5);
    if (!device7(c) || (n && (!out || !gm_fits_n(out, n, 4)))) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    for (uint32_t i = 0; i < n; ++i)
        wr32(out + 4 * i, 0);
    com_ret(c, D3D_OK_);
}

void Device7_GetCaps(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t out = arg(c, 1);
    if (!dev || !out || !gm_valid(out, D3DDEVICEDESC7_SIZE)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    write_device_desc7(out, g_devices7[1]);
    com_ret(c, D3D_OK_);
}

void Device7_GetDirect3D(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t out = arg(c, 1);
    ComObj *d3d = dev && dev->dev_d3d ? com_get(dev->dev_d3d) : nullptr;
    if (!d3d || !out) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    com_addref(d3d);
    com_out_ptr(out, com_view(d3d, IF_D3D7));
    com_ret(c, D3D_OK_);
}

// The device's one viewport: a viewport object the device owns, made with it.
ComObj *viewport7(ComObj *dev) {
    return dev->current_viewport ? com_get(dev->current_viewport) : nullptr;
}
void viewport7_fit(ComObj *dev, const ComObj *target) {
    if (ComObj *v = viewport7(dev)) {
        v->vp_x = v->vp_y = 0;
        v->vp_w = target ? target->width : 0;
        v->vp_h = target ? target->height : 0;
        v->vp_minz = 0.0f;
        v->vp_maxz = 1.0f;
    }
}
void Device7_SetRenderTarget(X86 *c) {
    ComObj *dev = device7(c);
    Device_SetRenderTarget(c);
    if (dev && !(c->r[R_EAX] & 0x80000000u))
        viewport7_fit(dev, com_get(dev->render_target));
}
void Device7_GetRenderTarget(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t out = arg(c, 1);
    ComObj *s = dev && dev->render_target ? com_get(dev->render_target) : nullptr;
    if (!dev || !out || !s) {
        if (out && gm_valid(out, 4))
            com_out_ptr(out, 0);
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    com_addref(s);
    com_out_ptr(out, com_view(s, IF_DDSURFACE7));
    com_ret(c, D3D_OK_);
}

void Device7_Clear(X86 *c) {
    ComObj *dev = device7(c);
    ComObj *v = dev ? viewport7(dev) : nullptr;
    if (!v) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    // No stencil buffer is advertised; a stencil clear has nothing to clear.
    viewport_clear_on(c, v, true, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER);
}

void Device7_SetViewport(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t a = arg(c, 1);
    ComObj *v = dev ? viewport7(dev) : nullptr;
    if (!v || !a || !gm_valid(a, D3DVIEWPORT7_SIZE)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    v->vp_x = rd32(a);
    v->vp_y = rd32(a + 4);
    v->vp_w = rd32(a + 8);
    v->vp_h = rd32(a + 12);
    v->vp_minz = rdf32(a + 16);
    v->vp_maxz = rdf32(a + 20);
    com_ret(c, D3D_OK_);
}
void Device7_GetViewport(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t a = arg(c, 1);
    ComObj *v = dev ? viewport7(dev) : nullptr;
    if (!v || !a || !gm_valid(a, D3DVIEWPORT7_SIZE)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    wr32(a, v->vp_x);
    wr32(a + 4, v->vp_y);
    wr32(a + 8, v->vp_w);
    wr32(a + 12, v->vp_h);
    wrf32(a + 16, v->vp_minz);
    wrf32(a + 20, v->vp_maxz);
    com_ret(c, D3D_OK_);
}

// World, view and projection go to the recorder; WORLD1..3 and the texture
// transforms are accepted and not applied (no vertex blending, no texture
// coordinate transforms).
void Device7_SetTransform(X86 *c) {
    if (device7(c) && arg(c, 1) >= D3DTRANSFORMSTATE_MAX && arg(c, 2)) {
        com_ret(c, D3D_OK_);
        return;
    }
    Device_SetTransform(c);
}
void Device7_GetTransform(X86 *c) {
    uint32_t m = arg(c, 2);
    if (device7(c) && arg(c, 1) >= D3DTRANSFORMSTATE_MAX && m && gm_valid(m, 64)) {
        static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        for (int i = 0; i < 16; ++i)
            wrf32(m + 4u * (uint32_t)i, identity[i]);
        com_ret(c, D3D_OK_);
        return;
    }
    // A transform never set reads as identity, as on Windows.
    ComObj *dev = device7(c);
    uint32_t t = arg(c, 1);
    if (dev && t && t < D3DTRANSFORMSTATE_MAX && !dev->transform_set[t] && m && gm_valid(m, 64)) {
        static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        for (int i = 0; i < 16; ++i)
            wrf32(m + 4u * (uint32_t)i, identity[i]);
        com_ret(c, D3D_OK_);
        return;
    }
    Device_GetTransform(c);
}
void Device7_MultiplyTransform(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t t = arg(c, 1);
    if (dev && t >= D3DTRANSFORMSTATE_MAX) {
        com_ret(c, D3D_OK_);
        return;
    }
    if (dev && t && !dev->transform_set[t]) {
        static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        memcpy(dev->transform[t], identity, sizeof identity);
    }
    Device_MultiplyTransform(c);
}

void Device7_SetMaterial(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t a = arg(c, 1);
    if (!dev || !a || !gm_valid(a, D3DMATERIAL7_SIZE)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    dev->material7.assign(gm_ptr(a), gm_ptr(a) + D3DMATERIAL7_SIZE);
    com_ret(c, D3D_OK_);
}
void Device7_GetMaterial(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t a = arg(c, 1);
    if (!dev || !a || !gm_valid(a, D3DMATERIAL7_SIZE)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    gm_zero(a, D3DMATERIAL7_SIZE);
    if (dev->material7.size() >= D3DMATERIAL7_SIZE)
        memcpy(gm_ptr(a), dev->material7.data(), D3DMATERIAL7_SIZE);
    com_ret(c, D3D_OK_);
}
const uint32_t LIGHT7_INDEX_LIMIT = 4096;
void Device7_SetLight(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t i = arg(c, 1), a = arg(c, 2);
    if (!dev || i >= LIGHT7_INDEX_LIMIT || !a || !gm_valid(a, D3DLIGHT7_SIZE)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (dev->lights7.size() <= i) {
        dev->lights7.resize(i + 1);
        dev->lights7_on.resize(i + 1, 0);
    }
    dev->lights7[i].assign(gm_ptr(a), gm_ptr(a) + D3DLIGHT7_SIZE);
    com_ret(c, D3D_OK_);
}
void Device7_GetLight(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t i = arg(c, 1), a = arg(c, 2);
    if (!dev || !a || !gm_valid(a, D3DLIGHT7_SIZE) || i >= dev->lights7.size() ||
        dev->lights7[i].size() < D3DLIGHT7_SIZE) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    memcpy(gm_ptr(a), dev->lights7[i].data(), D3DLIGHT7_SIZE);
    com_ret(c, D3D_OK_);
}
void Device7_LightEnable(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t i = arg(c, 1);
    if (!dev || i >= LIGHT7_INDEX_LIMIT) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (dev->lights7.size() <= i) {
        // Enabling a light never set gives the default: a white directional
        // light pointing down +z.
        dev->lights7.resize(i + 1);
        dev->lights7_on.resize(i + 1, 0);
    }
    if (dev->lights7[i].size() < D3DLIGHT7_SIZE) {
        std::vector<uint8_t> l(D3DLIGHT7_SIZE, 0);
        const uint32_t type = 3;
        const float one = 1.0f;
        memcpy(&l[0], &type, 4);
        for (int k = 0; k < 3; ++k)
            memcpy(&l[4 + 4 * k], &one, 4);
        memcpy(&l[72], &one, 4); // direction z
        dev->lights7[i] = l;
    }
    dev->lights7_on[i] = arg(c, 2) ? 1 : 0;
    com_ret(c, D3D_OK_);
}
void Device7_GetLightEnable(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t i = arg(c, 1), out = arg(c, 2);
    if (!dev || !out || !gm_valid(out, 4) || i >= dev->lights7.size()) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    wr32(out, dev->lights7_on[i] ? 1 : 0);
    com_ret(c, D3D_OK_);
}

void Device7_SetRenderState(X86 *c) {
    Device_SetRenderState(c);
}

// Textures: stage 0 is what draws; the others are kept for GetTexture.
void Device7_SetTexture(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t stage = arg(c, 1), ptr = arg(c, 2);
    ComObj *tex = ptr ? com_this(ptr) : nullptr;
    if (!dev || stage >= 8 || (ptr && (!tex || tex->kind != K_SURFACE))) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (tex) {
        com_addref(tex);
        if (!tex->texture_handle) {
            tex->texture_handle = g_next_texture_handle++;
            bind_handle(tex->texture_handle, tex->id);
            d3d_upload_texture(tex);
        }
    }
    if (ComObj *old = com_get(dev->tex7[stage]))
        com_release(old);
    dev->tex7[stage] = tex ? tex->id : 0;
    if (stage == 0)
        dev->bound_texture = dev->tex7[0];
    com_ret(c, D3D_OK_);
}
void Device7_GetTexture(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t stage = arg(c, 1), out = arg(c, 2);
    if (!dev || stage >= 8 || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    ComObj *tex = com_get(dev->tex7[stage]);
    if (tex)
        com_addref(tex);
    wr32(out, tex ? com_view(tex, IF_DDSURFACE7) : 0);
    com_ret(c, D3D_OK_);
}

uint32_t *stage_states7(ComObj *dev, uint32_t stage) {
    return stage == 0 ? dev->texture_stage : dev->tss7[stage];
}
void Device7_GetTextureStageState(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t stage = arg(c, 1), type = arg(c, 2), out = arg(c, 3);
    if (!dev || stage >= 8 || !type || type >= 32 || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    wr32(out, stage_states7(dev, stage)[type]);
    com_ret(c, D3D_OK_);
}
void Device7_SetTextureStageState(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t stage = arg(c, 1), type = arg(c, 2), value = arg(c, 3);
    if (!dev || stage >= 8 || !type || type >= 32) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    stage_states7(dev, stage)[type] = value;
    if (stage == 0) {
        switch (type) {
        case 12: // ADDRESS
        case 13: // ADDRESSU
        case 14: // ADDRESSV
            if (value >= 1 && value <= 4) {
                if (type != 14)
                    dev->render_state[D3DRENDERSTATE_TEXTUREADDRESSU] = value;
                if (type != 13)
                    dev->render_state[D3DRENDERSTATE_TEXTUREADDRESSV] = value;
            }
            break;
        case 16: // MAGFILTER: D3DTFG_POINT 1, LINEAR 2, the rest filter linearly
        case 17: // MINFILTER: D3DTFN_POINT 1, LINEAR 2, ANISOTROPIC 3
            dev->render_state[type == 16 ? D3DRENDERSTATE_TEXTUREMAG : D3DRENDERSTATE_TEXTUREMIN] =
                value <= 1 ? 1 : 2;
            break;
        default:
            break;
        }
    }
    com_ret(c, D3D_OK_);
}
// One pass when the second stage is off; a second stage that would change
// the colour is reported as a combination the device cannot draw, so a game
// that asks takes its single-texture path.
void Device7_ValidateDevice(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t out = arg(c, 1);
    if (!dev || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (dev->tss7[1][1] > 1 || dev->tss7[1][4] > 1) {
        wr32(out, 0);
        com_ret(c, 0x88760818u); // D3DERR_TOOMANYOPERATIONS
        return;
    }
    wr32(out, 1);
    com_ret(c, D3D_OK_);
}

// --- State blocks. A block records the states of its type when created and
// whenever captured, and puts them back when applied.
// D3DSBT_ALL 1, PIXELSTATE 2, VERTEXSTATE 3.
const uint8_t k_pixel_rs7[] = {7,  8,  9,  10,  14,  15,  16,  19,  20,  23,  24, 25,
                               26, 27, 36, 37,  38,  47,  52,  53,  54,  55,  56, 57,
                               58, 59, 60, 128, 129, 130, 131, 132, 133, 134, 135};
const uint8_t k_vertex_rs7[] = {9,   22,  28,  29,  34,  35,  36,  37,  38,  48,  136, 137,
                                139, 140, 141, 142, 143, 145, 146, 147, 148, 151, 152};
struct StateBlock7 {
    uint32_t type = 1;
    uint32_t rs[D3D_RENDERSTATE_MAX] = {0};
    uint32_t tss[8][32] = {{0}};
    uint32_t tex[8] = {0};
    float transform[D3DTRANSFORMSTATE_MAX][16] = {{0}};
    bool transform_set[D3DTRANSFORMSTATE_MAX] = {false};
    std::vector<uint8_t> material;
    std::vector<std::vector<uint8_t>> lights;
    std::vector<uint8_t> lights_on;
    uint32_t vp[4] = {0};
    float vpz[2] = {0, 1};
};
std::map<uint32_t, StateBlock7> &state_blocks7() {
    static auto *m = new std::map<uint32_t, StateBlock7>();
    return *m;
}
uint32_t g_next_state_block7 = 1;

bool in_list(const uint8_t *list, size_t n, uint32_t v) {
    return std::find(list, list + n, (uint8_t)v) != list + n;
}
// Copy between the device and a block, for the states the block's type holds.
void state_block7_transfer(ComObj *dev, StateBlock7 &b, bool capture) {
    const bool all = b.type == 1, pixel = b.type == 2, vertex = b.type == 3;
    for (uint32_t i = 0; i < D3D_RENDERSTATE_MAX; ++i) {
        bool mine = all || (pixel && in_list(k_pixel_rs7, sizeof k_pixel_rs7, i)) ||
                    (vertex && in_list(k_vertex_rs7, sizeof k_vertex_rs7, i));
        if (!mine)
            continue;
        if (capture)
            b.rs[i] = dev->render_state[i];
        else
            dev->render_state[i] = b.rs[i];
    }
    for (uint32_t s = 0; s < 8; ++s) {
        uint32_t *st = stage_states7(dev, s);
        for (uint32_t t = 1; t < 32; ++t) {
            // TEXCOORDINDEX (11) and TEXTURETRANSFORMFLAGS (24) are vertex
            // state; every other stage state is pixel state.
            bool vstate = t == 11 || t == 24;
            if (!(all || (pixel && !vstate) || (vertex && vstate)))
                continue;
            if (capture)
                b.tss[s][t] = st[t];
            else
                st[t] = b.tss[s][t];
        }
    }
    if (all) {
        for (uint32_t s = 0; s < 8; ++s) {
            if (capture) {
                b.tex[s] = dev->tex7[s];
            } else if (b.tex[s] != dev->tex7[s]) {
                ComObj *t = com_get(b.tex[s]);
                if (t)
                    com_addref(t);
                if (ComObj *old = com_get(dev->tex7[s]))
                    com_release(old);
                dev->tex7[s] = t ? t->id : 0;
            }
        }
        dev->bound_texture = dev->tex7[0];
        if (capture) {
            memcpy(b.transform, dev->transform, sizeof b.transform);
            memcpy(b.transform_set, dev->transform_set, sizeof b.transform_set);
        } else {
            memcpy(dev->transform, b.transform, sizeof b.transform);
            memcpy(dev->transform_set, b.transform_set, sizeof b.transform_set);
        }
        if (ComObj *v = viewport7(dev)) {
            if (capture) {
                b.vp[0] = v->vp_x, b.vp[1] = v->vp_y, b.vp[2] = v->vp_w, b.vp[3] = v->vp_h;
                b.vpz[0] = v->vp_minz, b.vpz[1] = v->vp_maxz;
            } else {
                v->vp_x = b.vp[0], v->vp_y = b.vp[1], v->vp_w = b.vp[2], v->vp_h = b.vp[3];
                v->vp_minz = b.vpz[0], v->vp_maxz = b.vpz[1];
            }
        }
    }
    if (all || vertex) {
        if (capture) {
            b.material = dev->material7;
            b.lights = dev->lights7;
            b.lights_on = dev->lights7_on;
        } else {
            dev->material7 = b.material;
            dev->lights7 = b.lights;
            dev->lights7_on = b.lights_on;
        }
    }
}
void Device7_CreateStateBlock(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t type = arg(c, 1), out = arg(c, 2);
    if (!dev || type < 1 || type > 3 || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    uint32_t h = g_next_state_block7++;
    StateBlock7 &b = state_blocks7()[h];
    b.type = type;
    state_block7_transfer(dev, b, true);
    wr32(out, h);
    com_ret(c, D3D_OK_);
}
void state_block7_call(X86 *c, bool capture) {
    ComObj *dev = device7(c);
    auto it = state_blocks7().find(arg(c, 1));
    if (!dev || it == state_blocks7().end()) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    state_block7_transfer(dev, it->second, capture);
    com_ret(c, D3D_OK_);
}
void Device7_ApplyStateBlock(X86 *c) {
    state_block7_call(c, false);
}
void Device7_CaptureStateBlock(X86 *c) {
    state_block7_call(c, true);
}
void Device7_DeleteStateBlock(X86 *c) {
    if (!device7(c) || !state_blocks7().erase(arg(c, 1))) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    com_ret(c, D3D_OK_);
}
// Recording a block between Begin and End is approximated by a block of
// every state as it stands at End.
void Device7_BeginStateBlock(X86 *c) {
    log_once("d3d7.sbrecord", "d3d7: BeginStateBlock: the block records all states at End");
    com_ret(c, device7(c) ? D3D_OK_ : DDERR_INVALIDOBJECT);
}
void Device7_EndStateBlock(X86 *c) {
    ComObj *dev = device7(c);
    uint32_t out = arg(c, 1);
    if (!dev || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    uint32_t h = g_next_state_block7++;
    StateBlock7 &b = state_blocks7()[h];
    b.type = 1;
    state_block7_transfer(dev, b, true);
    wr32(out, h);
    com_ret(c, D3D_OK_);
}

void Device7_PreLoad(X86 *c) {
    com_ret(c, device7(c) ? D3D_OK_ : DDERR_INVALIDOBJECT);
}
void Device7_SetClipPlane(X86 *c) {
    com_ret(c, device7(c) ? D3D_OK_ : DDERR_INVALIDOBJECT);
}
void Device7_GetClipPlane(X86 *c) {
    uint32_t out = arg(c, 2);
    if (!device7(c) || !out || !gm_valid(out, 16)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    gm_zero(out, 16);
    com_ret(c, D3D_OK_);
}
DX_STUB(Device7_Load, DDERR_UNSUPPORTED)
void Device7_GetInfo(X86 *c) {
    com_ret(c, 1); // S_FALSE: no device statistics in a retail runtime
}

const ComMethod g_device7[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"GetCaps", 2, Device7_GetCaps},
    {"EnumTextureFormats", 3, Device_EnumTextureFormats},
    {"BeginScene", 1, Device_BeginScene},
    {"EndScene", 1, Device_EndScene},
    {"GetDirect3D", 2, Device7_GetDirect3D},
    {"SetRenderTarget", 3, Device7_SetRenderTarget},
    {"GetRenderTarget", 2, Device7_GetRenderTarget},
    {"Clear", 7, Device7_Clear},
    {"SetTransform", 3, Device7_SetTransform},
    {"GetTransform", 3, Device7_GetTransform},
    {"SetViewport", 2, Device7_SetViewport},
    {"MultiplyTransform", 3, Device7_MultiplyTransform},
    {"GetViewport", 2, Device7_GetViewport},
    {"SetMaterial", 2, Device7_SetMaterial},
    {"GetMaterial", 2, Device7_GetMaterial},
    {"SetLight", 3, Device7_SetLight},
    {"GetLight", 3, Device7_GetLight},
    {"SetRenderState", 3, Device7_SetRenderState},
    {"GetRenderState", 3, Device_GetRenderState},
    {"BeginStateBlock", 1, Device7_BeginStateBlock},
    {"EndStateBlock", 2, Device7_EndStateBlock},
    {"PreLoad", 2, Device7_PreLoad},
    {"DrawPrimitive", 6, Device7_DrawPrimitive},
    {"DrawIndexedPrimitive", 8, Device7_DrawIndexedPrimitive},
    {"SetClipStatus", 2, Device_SetClipStatus},
    {"GetClipStatus", 2, Device_GetClipStatus},
    {"DrawPrimitiveStrided", 6, Device7_DrawPrimitiveStrided},
    {"DrawIndexedPrimitiveStrided", 8, Device7_DrawIndexedPrimitiveStrided},
    {"DrawPrimitiveVB", 6, Device7_DrawPrimitiveVB},
    {"DrawIndexedPrimitiveVB", 8, Device7_DrawIndexedPrimitiveVB},
    {"ComputeSphereVisibility", 6, Device7_ComputeSphereVisibility},
    {"GetTexture", 3, Device7_GetTexture},
    {"SetTexture", 3, Device7_SetTexture},
    {"GetTextureStageState", 4, Device7_GetTextureStageState},
    {"SetTextureStageState", 4, Device7_SetTextureStageState},
    {"ValidateDevice", 2, Device7_ValidateDevice},
    {"ApplyStateBlock", 2, Device7_ApplyStateBlock},
    {"CaptureStateBlock", 2, Device7_CaptureStateBlock},
    {"DeleteStateBlock", 2, Device7_DeleteStateBlock},
    {"CreateStateBlock", 3, Device7_CreateStateBlock},
    {"Load", 6, Device7_Load},
    {"LightEnable", 3, Device7_LightEnable},
    {"GetLightEnable", 3, Device7_GetLightEnable},
    {"SetClipPlane", 3, Device7_SetClipPlane},
    {"GetClipPlane", 3, Device7_GetClipPlane},
    {"GetInfo", 4, Device7_GetInfo},
};

// --- IDirect3DVertexBuffer7
void VB7_Lock(X86 *c) {
    ComObj *vb = this_vb7(c);
    uint32_t ptr = arg(c, 2), size = arg(c, 3);
    if (!vb || !ptr || !gm_valid(ptr, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    wr32(ptr, vb->vb_mem);
    if (size && gm_valid(size, 4))
        wr32(size, vb->vb_count * vb->vb_stride);
    ++vb->vb_locks;
    com_ret(c, D3D_OK_);
}
void VB7_Unlock(X86 *c) {
    ComObj *vb = this_vb7(c);
    if (!vb) {
        com_ret(c, DDERR_INVALIDOBJECT);
        return;
    }
    if (vb->vb_locks)
        --vb->vb_locks;
    com_ret(c, D3D_OK_);
}
void VB7_GetVertexBufferDesc(X86 *c) {
    ComObj *vb = this_vb7(c);
    uint32_t out = arg(c, 1);
    if (!vb || !out || !gm_valid(out, 16)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    wr32(out, 16);
    wr32(out + 4, 0x800); // D3DVBCAPS_SYSTEMMEMORY
    wr32(out + 8, vb->vb_fvf);
    wr32(out + 12, vb->vb_count);
    com_ret(c, D3D_OK_);
}
void VB7_Optimize(X86 *c) {
    com_ret(c, this_vb7(c) ? D3D_OK_ : DDERR_INVALIDOBJECT);
}
// ProcessVertices(op, destIndex, count, srcBuffer, srcIndex, device, flags):
// the source's positions through the device's world, view and projection and
// its viewport into the destination's screen-space (XYZRHW) records; colours
// and the first texture coordinates are copied where both formats have them.
// D3DVOP_LIGHT lights them as a draw would. Games use it to find where a 3D
// point lands on screen.
void VB7_ProcessVertices(X86 *c) {
    ComObj *dst = this_vb7(c);
    uint32_t op = arg(c, 1), di = arg(c, 2), n = arg(c, 3), sp = arg(c, 4), si = arg(c, 5);
    ComObj *src = sp ? com_this(sp) : nullptr;
    ComObj *dev = arg(c, 6) ? com_this(arg(c, 6)) : nullptr;
    FvfLayout ld, ls;
    if (!dst || !src || src->kind != K_D3DVB7 || !dev || dev->kind != K_D3DDEVICE ||
        !fvf_layout(dst->vb_fvf, ld) || !fvf_layout(src->vb_fvf, ls) || ls.rhw ||
        di > dst->vb_count || n > dst->vb_count - di || si > src->vb_count ||
        n > src->vb_count - si) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    if (!(op & 1)) { // no D3DVOP_TRANSFORM: nothing this can usefully do
        com_ret(c, D3D_OK_);
        return;
    }
    static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float m[16], wv[16];
    // Row-major D3D matrices: clip = p * world * view * projection.
    auto mul = [](const float *a, const float *b, float *o) {
        for (int r = 0; r < 4; ++r)
            for (int col = 0; col < 4; ++col) {
                float v = 0;
                for (int k = 0; k < 4; ++k)
                    v += a[r * 4 + k] * b[k * 4 + col];
                o[r * 4 + col] = v;
            }
    };
    mul(dev->transform_set[1] ? dev->transform[1] : identity,
        dev->transform_set[2] ? dev->transform[2] : identity, wv);
    mul(wv, dev->transform_set[3] ? dev->transform[3] : identity, m);
    const ComObj *vp = viewport7(dev);
    const float vx = vp ? (float)vp->vp_x : 0, vy = vp ? (float)vp->vp_y : 0;
    const float vw = vp ? (float)vp->vp_w : 640, vh = vp ? (float)vp->vp_h : 480;
    const float minz = vp ? vp->vp_minz : 0, maxz = vp ? vp->vp_maxz : 1;
    // Lit colours, when asked, come from the same pipeline a draw uses.
    uint32_t lit = 0;
    if ((op & 4) && ld.diffuse >= 0) {
        VertexSource vs;
        if (interleaved_source(src->vb_fvf, src->vb_mem + si * src->vb_stride, n, tex_set7(dev),
                               vs)) {
            uint32_t saved[2] = {dev->render_state[RS7_TEXTUREHANDLE],
                                 dev->render_state[RS7_TEXTUREMAPBLEND]};
            if (!convert7(dev, vs, n, &lit))
                lit = 0;
            dev->render_state[RS7_TEXTUREHANDLE] = saved[0];
            dev->render_state[RS7_TEXTUREMAPBLEND] = saved[1];
        }
    }
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t a = src->vb_mem + (si + i) * src->vb_stride;
        const uint32_t b = dst->vb_mem + (di + i) * dst->vb_stride;
        const float x = rdf32(a), y = rdf32(a + 4), z = rdf32(a + 8);
        float o[4];
        for (int k = 0; k < 4; ++k)
            o[k] = x * m[0 * 4 + k] + y * m[1 * 4 + k] + z * m[2 * 4 + k] + m[3 * 4 + k];
        const float rhw = o[3] != 0 ? 1.0f / o[3] : 0.0f;
        wrf32(b, vx + (o[0] * rhw * 0.5f + 0.5f) * vw);
        wrf32(b + 4, vy + (0.5f - o[1] * rhw * 0.5f) * vh);
        wrf32(b + 8, minz + o[2] * rhw * (maxz - minz));
        if (ld.rhw)
            wrf32(b + 12, rhw);
        if (ld.diffuse >= 0)
            wr32(b + ld.diffuse, lit               ? rd32(lit + i * 32 + 16)
                                 : ls.diffuse >= 0 ? rd32(a + ls.diffuse)
                                                   : 0xffffffffu);
        if (ld.specular >= 0)
            wr32(b + ld.specular, ls.specular >= 0 ? rd32(a + ls.specular) : 0);
        for (uint32_t t = 0; t < ld.tex_count && t < ls.tex_count; ++t) {
            wr32(b + ld.tex[t], rd32(a + ls.tex[t]));
            wr32(b + ld.tex[t] + 4, rd32(a + ls.tex[t] + 4));
        }
    }
    com_ret(c, D3D_OK_);
}
void VB7_ProcessVerticesStrided(X86 *c) {
    log_once("d3d7.processverticesstrided",
             "d3d7: IDirect3DVertexBuffer7::ProcessVerticesStrided is not implemented");
    com_ret(c, DDERR_UNSUPPORTED);
}
const ComMethod g_vb7[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"Lock", 4, VB7_Lock},
    {"Unlock", 1, VB7_Unlock},
    {"ProcessVertices", 8, VB7_ProcessVertices},
    {"GetVertexBufferDesc", 2, VB7_GetVertexBufferDesc},
    {"Optimize", 3, VB7_Optimize},
    {"ProcessVerticesStrided", 8, VB7_ProcessVerticesStrided},
};
void vb7_destroy(ComObj *vb) {
    if (vb->vb_mem)
        heap_free(vb->vb_mem);
    vb->vb_mem = 0;
}

// --- IDirect3D7 (a view on the DirectDraw object)
void D3D7_EnumDevices(X86 *c) {
    uint32_t cb = arg(c, 1), ctx = arg(c, 2);
    if (!this_d3d(c) || !cb) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    for (const Dev7Entry &e : g_devices7) {
        uint32_t base = scratch(128 + 128 + D3DDEVICEDESC7_SIZE);
        if (!base)
            break;
        uint32_t desc = base, name = base + 128, dd = base + 256;
        gm_put_str(desc, e.desc, 128);
        gm_put_str(name, e.name, 128);
        write_device_desc7(dd, e);
        if (guest_call(c, cb, desc, name, dd, ctx) != DDENUMRET_OK)
            break;
    }
    com_ret(c, D3D_OK_);
}

void D3D7_CreateDevice(X86 *c) {
    ComObj *d3d = this_d3d(c);
    uint32_t guid = arg(c, 1), surf = arg(c, 2), out = arg(c, 3);
    if (!d3d || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    com_out_ptr(out, 0);
    ComObj *target = surf ? com_this(surf) : nullptr;
    if (!target || target->kind != K_SURFACE) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    bool known = false;
    for (const Dev7Entry &e : g_devices7)
        known |= guid_equals(guid, e.guid);
    if (!known) {
        com_ret(c, DDERR_NOTFOUND);
        return;
    }
    ComObj *dev = com_new(K_D3DDEVICE);
    dev->device7 = true;
    ddraw_note_device(1);
    dev->dev_d3d = d3d->id;
    dev->render_target = target->id;
    com_addref(target);
    set_render_target(target);
    // The device's viewport, the whole target until SetViewport.
    ComObj *vp = com_new(K_VIEWPORT);
    vp->vp_device = dev->id;
    dev->viewports.push_back(vp->id);
    dev->current_viewport = vp->id;
    viewport7_fit(dev, target);

    // Direct3D 7's defaults (Wine's d3d_device_create and the DirectX 7 SDK).
    uint32_t *rs = dev->render_state;
    rs[D3DRENDERSTATE_ZENABLE] = target->zbuffer_obj ? 1 : 0;
    rs[D3DRENDERSTATE_ZWRITEENABLE] = 1;
    rs[D3DRENDERSTATE_ZFUNC] = 4;     // LESSEQUAL
    rs[D3DRENDERSTATE_FILLMODE] = 3;  // SOLID
    rs[D3DRENDERSTATE_SHADEMODE] = 2; // GOURAUD
    rs[D3DRENDERSTATE_CULLMODE] = 3;  // CCW
    rs[D3DRENDERSTATE_SRCBLEND] = 2;  // ONE
    rs[D3DRENDERSTATE_DESTBLEND] = 1; // ZERO
    rs[D3DRENDERSTATE_ALPHAFUNC] = 8; // ALWAYS
    rs[D3DRENDERSTATE_TEXTUREMAG] = 1;
    rs[D3DRENDERSTATE_TEXTUREMIN] = 1;
    rs[D3DRENDERSTATE_TEXTUREADDRESSU] = 1;
    rs[D3DRENDERSTATE_TEXTUREADDRESSV] = 1;
    rs[RS7_TEXTUREMAPBLEND] = 2;
    rs[RS7_TEXTUREFACTOR] = 0xffffffffu;
    rs[136] = 1; // CLIPPING
    rs[RS7_LIGHTING] = 1;
    rs[RS7_COLORVERTEX] = 1;
    rs[RS7_DIFFUSEMATERIALSOURCE] = 1;  // COLOR1
    rs[RS7_SPECULARMATERIALSOURCE] = 2; // COLOR2
    rs[RS7_AMBIENTMATERIALSOURCE] = 0;  // MATERIAL
    rs[RS7_EMISSIVEMATERIALSOURCE] = 0;
    const float one = 1.0f;
    memcpy(&rs[RS7_FOGEND], &one, 4);
    memcpy(&rs[RS7_FOGDENSITY], &one, 4);
    for (uint32_t s = 0; s < 8; ++s) {
        uint32_t *t = stage_states7(dev, s);
        t[1] = s == 0 ? 4 : 1; // COLOROP: MODULATE on stage 0, else DISABLE
        t[2] = t[5] = 2;       // ARG1 = TEXTURE
        t[3] = t[6] = 1;       // ARG2 = CURRENT
        t[4] = s == 0 ? 2 : 1; // ALPHAOP: SELECTARG1 on stage 0, else DISABLE
        t[11] = s;             // TEXCOORDINDEX
        t[12] = t[13] = t[14] = 1;
        t[16] = t[17] = t[18] = 1;
    }
    uint32_t view = com_view(dev, IF_D3DDEVICE7);
    if (!view) {
        com_release(dev);
        com_ret(c, E_OUTOFMEMORY);
        return;
    }
    com_out_ptr(out, view);
    LOGV("d3d7: created a device on the %ux%ux%u surface #%u", target->width, target->height,
         target->bpp, target->id);
    com_ret(c, D3D_OK_);
}

void D3D7_CreateVertexBuffer(X86 *c) {
    uint32_t desc = arg(c, 1), out = arg(c, 2);
    if (!this_d3d(c) || !desc || !gm_valid(desc, 16) || !out || !gm_valid(out, 4)) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    wr32(out, 0);
    FvfLayout l;
    uint32_t fvf = rd32(desc + 8), count = rd32(desc + 12);
    if (!fvf_layout(fvf, l) || !count || count > 0x100000u) {
        com_ret(c, DDERR_INVALIDPARAMS);
        return;
    }
    ComObj *vb = com_new(K_D3DVB7);
    vb->vb_fvf = fvf;
    vb->vb_count = count;
    vb->vb_stride = l.stride;
    vb->vb_mem = heap_alloc(count * l.stride, true, 16);
    uint32_t view = vb->vb_mem ? com_view(vb, IF_D3DVERTEXBUFFER7) : 0;
    if (!view) {
        com_release(vb);
        com_ret(c, E_OUTOFMEMORY);
        return;
    }
    com_out_ptr(out, view);
    com_ret(c, D3D_OK_);
}

// The depth formats of every DirectX 7 device, the transform-and-lighting
// HAL's included.
void D3D7_EnumZBufferFormats(X86 *c) {
    uint32_t cb = arg(c, 2), ctx = arg(c, 3);
    bool known = false;
    for (const Dev7Entry &e : g_devices7)
        known |= guid_equals(arg(c, 1), e.guid);
    if (!this_d3d(c) || !cb || !known) {
        if (!known && arg(c, 1) && gm_valid(arg(c, 1), 16))
            LOGW("d3d7: EnumZBufferFormats for device %08x-..., which is not one of ours",
                 rd32(arg(c, 1)));
        com_ret(c, known ? DDERR_INVALIDPARAMS : DDERR_NOTFOUND);
        return;
    }
    uint32_t pf = scratch(DDPF_SIZE);
    if (!pf) {
        com_ret(c, E_OUTOFMEMORY);
        return;
    }
    wr32(pf, DDPF_SIZE);
    wr32(pf + 4, DDPF_ZBUFFER);
    wr32(pf + 12, 16);
    wr32(pf + 20, 0xffff);
    guest_call(c, cb, pf, ctx);
    com_ret(c, D3D_OK_);
}

const ComMethod g_d3d7[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"EnumDevices", 3, D3D7_EnumDevices},
    {"CreateDevice", 4, D3D7_CreateDevice},
    {"CreateVertexBuffer", 4, D3D7_CreateVertexBuffer},
    {"EnumZBufferFormats", 4, D3D7_EnumZBufferFormats},
    {"EvictManagedTextures", 1, D3D3_EvictManagedTextures},
};

void device_destroy(ComObj *dev) {
    if (dev->device7) {
        // Version 7 holds one reference per stage; stage 0's is tex7[0].
        for (uint32_t &id : dev->tex7) {
            if (ComObj *t = com_get(id))
                com_release(t);
            id = 0;
        }
    } else if (ComObj *t = com_get(dev->bound_texture)) {
        com_release(t);
    }
    dev->bound_texture = 0;
    ddraw_note_device(0);
    for (uint32_t id : dev->viewports) {
        ComObj *v = com_get(id);
        if (v)
            com_release(v);
    }
    dev->viewports.clear();
    if (dev->render_target) {
        ComObj *s = com_get(dev->render_target);
        // set_render_target flushes the target it is leaving, which is the
        // last thing the device owes it.
        if (s && s->id == g_render_target)
            set_render_target(nullptr);
        dev->render_target = 0;
        if (s)
            com_release(s);
    }
}

void viewport_destroy(ComObj *v) {
    for (uint32_t id : v->lights) {
        ComObj *l = com_get(id);
        if (l)
            com_release(l);
    }
    v->lights.clear();
}

// QueryInterface on a surface may be asking for IDirect3DTexture2, which is
// the same object seen as a texture; com.cpp handles that through the view
// table, so the hook only has to allow it.
ComObj *surface_qi(ComObj *self, ComIface want) {
    if (want == IF_D3DTEXTURE2 || want == IF_D3DTEXTURE)
        return self;
    return nullptr;
}

} // namespace

// ---------------------------------------------------------------------------
// Cross-module entry points
// ---------------------------------------------------------------------------
// IDirect3D and IDirect3D2 are interfaces on the DirectDraw object itself, so
// there is nothing to create: com_view hands out another view of the same
// object, which shares its reference count and its controlling IUnknown. That
// is what DirectX does, and it is why releasing an IDirect3D2 decrements the
// same counter an IDirectDraw release does.
ComObj *d3d_for_ddraw(ComObj *dd) {
    return (dd && dd->kind == K_DDRAW) ? dd : nullptr;
}

// Any surface may be asked about, not only the current render target: a scene
// can still be waiting in the host for a surface the device has already
// stopped pointing at, and those pixels belong to that surface. The host
// answers for the one it holds pixels for and ignores every other, so this
// only has to describe the surface and ask.
void d3d_flush_surface(ComObj *s, const char *why) {
    if (!host_d3d_legacy_writeback())
        return;
    if (g_arena_discarded) {
        // The invariant, stated where it can be caught: after the arena goes,
        // the host has already been told to drop what it held, and nothing
        // should be asking a surface that no longer has memory for anything.
        log_once("d3d.flush.reset",
                 "d3d: a flush was asked for after the guest arena was discarded; "
                 "the pixels it would have been written to are gone, so nothing "
                 "was written");
        return;
    }
    if (!g_render_target_ever)
        return; // no device has ever named a target
    if (!s || s->kind != K_SURFACE || !s->pixels)
        return;
    HostD3DSurface d;
    describe_surface(s, &d);
    host_d3d_flush_surface(&d, why ? why : "?");
}

void d3d_forget_surface(ComObj *s) {
    if (s && s->texture_handle)
        uploaded_revisions().erase(s->texture_handle);
    if (!s || !g_render_target || s->id != g_render_target)
        return;
    set_render_target(nullptr);
}

void d3d_retarget_surface(ComObj *s) {
    if (!s || !g_render_target || s->id != g_render_target)
        return;
    set_render_target(s);
}

// Publish one texture revision, hashing the source content for replacement providers.
// Provider RGBA pixels augment the original descriptor so the renderer can retain both.
void d3d_upload_texture(ComObj *s) {
    if (!s || s->kind != K_SURFACE || !s->texture_handle || !s->pixels)
        return;
    s->tex_dirty = false;
    HostD3DTexture t;
    memset(&t, 0, sizeof t);
    t.handle = s->texture_handle;
    // The surface's own content revision. One number for both: a draw naming
    // revision 4 and a blit record naming revision 4 mean the same pixels.
    t.revision = ddraw_surface_revision(s->id);
    auto uploaded = uploaded_revisions().find(t.handle);
    if (uploaded != uploaded_revisions().end() && uploaded->second == t.revision)
        return;
    uploaded_revisions()[t.handle] = t.revision;
    t.pixels = gm_ptr(s->pixels);
    t.width = (int32_t)s->width;
    t.height = (int32_t)s->height;
    t.pitch = (int32_t)s->pitch;
    t.bpp = (int32_t)s->bpp;
    t.rmask = s->rmask;
    t.gmask = s->gmask;
    t.bmask = s->bmask;
    t.amask = s->amask;
    // ddraw_effective_palette, not the raw palette_obj, so the palette this
    // upload resolves against is the same one Palette_SetEntries uses to
    // decide which textures its change affects. Two different answers here
    // would leave a texture stale exactly when it mattered.
    const ComObj *pal = ddraw_effective_palette(s);
    t.palette = (s->bpp <= 8 && pal) ? pal->pal : nullptr;
    t.colorkey_lo = s->ckey_src_lo;
    t.colorkey_hi = s->ckey_src_hi;
    t.has_colorkey = s->has_ckey_src ? 1 : 0;

    // The DirectDraw texture handle is a slot number the game reuses, so it is
    // not an identity a mod can key on across runs. Hash the CONTENT instead:
    // pixels, palette and dimensions, FNV-1a, computed once per upload.
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&hash](const void *p, size_t n) {
        const uint8_t *b = (const uint8_t *)p;
        for (size_t i = 0; i < n; ++i) {
            hash ^= b[i];
            hash *= 1099511628211ull;
        }
    };
    mix(&t.width, sizeof t.width);
    mix(&t.height, sizeof t.height);
    mix(&t.bpp, sizeof t.bpp);
    // The surface's STORAGE bytes per pixel, which is not its nominal depth
    // and not two for everything above eight. ddraw.cpp:84 is the rule and
    // this repeats it: 8 or less is one byte, 16 or less is two, anything
    // above is four. A 24-bpp surface is stored four bytes to the pixel, so
    // hashing three would leave a byte of every pixel out, and two textures
    // differing only there would be handed the same override.
    const size_t texel = t.bpp <= 8 ? 1u : (t.bpp <= 16 ? 2u : 4u);
    for (int32_t y = 0; y < t.height; ++y)
        mix((const uint8_t *)t.pixels + (size_t)y * t.pitch, (size_t)t.width * texel);
    if (t.palette)
        mix(t.palette, 256 * sizeof(uint32_t));

    const uint64_t mod_hash = hash; // retain the original provider hash contract
    mix(&t.rmask, sizeof(t.rmask));
    mix(&t.gmask, sizeof(t.gmask));
    mix(&t.bmask, sizeof(t.bmask));
    mix(&t.amask, sizeof(t.amask));
    mix(&t.has_colorkey, sizeof(t.has_colorkey));
    if (t.has_colorkey) {
        mix(&t.colorkey_lo, sizeof(t.colorkey_lo));
        mix(&t.colorkey_hi, sizeof(t.colorkey_hi));
    }
    t.content_hash = hash;
    PopTextureReplacement over{};
    if (mods_texture_override_ex(mod_hash, t.width, t.height, t.bpp, &over)) {
        HostD3DTexture rgba = t;
        rgba.original = &t;
        rgba.pixels = over.pixels;
        rgba.width = over.width;
        rgba.height = over.height;
        rgba.bpp = 32;
        rgba.pitch = over.pitch;
        rgba.rmask = 0x000000ffu;
        rgba.gmask = 0x0000ff00u;
        rgba.bmask = 0x00ff0000u;
        rgba.amask = 0xff000000u;
        rgba.palette = nullptr;
        rgba.has_colorkey = 0;
        host_d3d_texture(&rgba);
        return;
    }
    host_d3d_texture(&t);
}

void d3d_reset() {
    // The scratch block, the immediate-mode vertex buffer and every handle
    // mapping addressed the arena mem_init discarded.
    g_scratch = 0;
    g_conv7 = 0;
    g_conv7_size = 0;
    state_blocks7().clear();
    g_scratch_size = 0;
    g_im_buffer = 0;
    g_im_capacity = 0;
    g_im_count = 0;
    g_im_source = 0;
    g_im_active = false;
    im_indices().clear();
    handles().clear();
    uploaded_revisions().clear();
    g_next_texture_handle = TEXTURE_HANDLE_BASE;
    g_next_material_handle = MATERIAL_HANDLE_BASE;
    // The render target went with the arena, and so did the surface its pixels
    // lived in. The host is told to DROP what it is holding, not to write it
    // back: host_d3d_set_render_target(nullptr) means "the device stopped
    // pointing at this", which is a reason to flush, and the memory to flush
    // into does not exist any more.
    g_render_target = 0;
    g_render_target_ever = false;
    g_arena_discarded = true;
    host_d3d_discard();
}

void d3d_register() {
    static bool done = false;
    if (done)
        return;
    done = true;

    com_define(IF_D3D, "DDRAW.dll", "IDirect3D", g_d3d1, std::size(g_d3d1));
    com_define(IF_D3D2, "DDRAW.dll", "IDirect3D2", g_d3d2, std::size(g_d3d2));
    com_define(IF_D3DDEVICE2, "DDRAW.dll", "IDirect3DDevice2", g_device2, std::size(g_device2));
    com_define(IF_D3DVIEWPORT2, "DDRAW.dll", "IDirect3DViewport2", g_viewport2,
               std::size(g_viewport2));
    com_define(IF_D3DMATERIAL2, "DDRAW.dll", "IDirect3DMaterial2", g_material2,
               std::size(g_material2));
    com_define(IF_D3DLIGHT, "DDRAW.dll", "IDirect3DLight", g_light, std::size(g_light));
    com_define(IF_D3DTEXTURE2, "DDRAW.dll", "IDirect3DTexture2", g_texture2, std::size(g_texture2));

    com_define(IF_D3D3, "DDRAW.dll", "IDirect3D3", g_d3d3.data(), g_d3d3.size());
    com_define(IF_D3DDEVICE3, "DDRAW.dll", "IDirect3DDevice3", g_device3.data(), g_device3.size());
    com_define(IF_D3DVIEWPORT3, "DDRAW.dll", "IDirect3DViewport3", g_viewport3.data(),
               g_viewport3.size());
    com_define(IF_D3DMATERIAL3, "DDRAW.dll", "IDirect3DMaterial3", g_material2,
               std::size(g_material2));
    com_bind(IF_D3D3, K_DDRAW);
    com_bind(IF_D3DDEVICE3, K_D3DDEVICE);
    com_bind(IF_D3DVIEWPORT3, K_VIEWPORT);
    com_bind(IF_D3DMATERIAL3, K_MATERIAL);
    com_register_iid(IF_D3D3, IID_IDirect3D3_);
    com_register_iid(IF_D3DDEVICE3, IID_IDirect3DDevice3_);
    com_register_iid(IF_D3DVIEWPORT3, IID_IDirect3DViewport3_);
    com_register_iid(IF_D3DMATERIAL3, IID_IDirect3DMaterial3_);

    // All Direct3D factory interfaces live on the DirectDraw object.
    com_bind(IF_D3D, K_DDRAW);
    com_bind(IF_D3D2, K_DDRAW);
    com_bind(IF_D3DDEVICE2, K_D3DDEVICE);
    com_bind(IF_D3DVIEWPORT2, K_VIEWPORT);
    com_bind(IF_D3DMATERIAL2, K_MATERIAL);
    com_bind(IF_D3DLIGHT, K_LIGHT);
    com_bind(IF_D3DTEXTURE2, K_SURFACE); // a texture is a view on a surface

    com_register_iid(IF_D3D, IID_IDirect3D_);
    com_register_iid(IF_D3D2, IID_IDirect3D2_);
    com_register_iid(IF_D3DDEVICE2, IID_IDirect3DDevice2_);
    com_register_iid(IF_D3DVIEWPORT2, IID_IDirect3DViewport2_);
    com_register_iid(IF_D3DMATERIAL2, IID_IDirect3DMaterial2_);
    com_register_iid(IF_D3DLIGHT, IID_IDirect3DLight_);
    com_register_iid(IF_D3DTEXTURE2, IID_IDirect3DTexture2_);

    // Version 1: execute buffers. The viewport's methods are a prefix of
    // Viewport2's, so it shares that table.
    com_define(IF_D3DDEVICE, "DDRAW.dll", "IDirect3DDevice", g_device1, std::size(g_device1));
    com_define(IF_D3DVIEWPORT, "DDRAW.dll", "IDirect3DViewport", g_viewport2, 16);
    com_define(IF_D3DMATERIAL, "DDRAW.dll", "IDirect3DMaterial", g_material1,
               std::size(g_material1));
    com_define(IF_D3DTEXTURE, "DDRAW.dll", "IDirect3DTexture", g_texture1, std::size(g_texture1));
    com_define(IF_D3DEXECUTEBUFFER, "DDRAW.dll", "IDirect3DExecuteBuffer", g_execbuf,
               std::size(g_execbuf));
    com_bind(IF_D3DDEVICE, K_D3DDEVICE);
    com_bind(IF_D3DVIEWPORT, K_VIEWPORT);
    com_bind(IF_D3DMATERIAL, K_MATERIAL);
    com_bind(IF_D3DTEXTURE, K_SURFACE);
    com_bind(IF_D3DEXECUTEBUFFER, K_EXECBUF);
    com_register_iid(IF_D3DDEVICE, IID_IDirect3DDevice_);
    com_register_iid(IF_D3DVIEWPORT, IID_IDirect3DViewport_);
    com_register_iid(IF_D3DMATERIAL, IID_IDirect3DMaterial_);
    com_register_iid(IF_D3DTEXTURE, IID_IDirect3DTexture_);
    com_register_iid(IF_D3DEXECUTEBUFFER, IID_IDirect3DExecuteBuffer_);
    com_set_destructor(K_EXECBUF, execbuf_destroy);

    com_define(IF_D3D7, "DDRAW.dll", "IDirect3D7", g_d3d7, std::size(g_d3d7));
    com_define(IF_D3DDEVICE7, "DDRAW.dll", "IDirect3DDevice7", g_device7, std::size(g_device7));
    com_define(IF_D3DVERTEXBUFFER7, "DDRAW.dll", "IDirect3DVertexBuffer7", g_vb7, std::size(g_vb7));
    com_bind(IF_D3D7, K_DDRAW);
    com_bind(IF_D3DDEVICE7, K_D3DDEVICE);
    com_bind(IF_D3DVERTEXBUFFER7, K_D3DVB7);
    com_register_iid(IF_D3D7, IID_IDirect3D7_);
    com_register_iid(IF_D3DDEVICE7, IID_IDirect3DDevice7_);
    com_register_iid(IF_D3DVERTEXBUFFER7, IID_IDirect3DVertexBuffer7_);
    com_set_destructor(K_D3DVB7, vb7_destroy);

    com_set_destructor(K_D3DDEVICE, device_destroy);
    com_set_destructor(K_VIEWPORT, viewport_destroy);
    com_set_qi_hook(K_SURFACE, surface_qi);
}

void d3d_read_surface(ComObj *s, const int32_t *rect, HostReadReason reason) {
    if (!s || s->kind != K_SURFACE || !s->pixels || g_arena_discarded)
        return;
    HostD3DSurface d;
    describe_surface(s, &d);
    host_d3d_replay_barrier(&d, ddraw_surface_generation(s->id), ddraw_peek_seq());
    HostDirtyRect r{};
    if (rect)
        r = {rect[0], rect[1], rect[2], rect[3]};
    if (host_d3d_legacy_writeback())
        host_d3d_flush_surface(&d, "legacy reader");
    int rc =
        host_d3d_make_coherent(&d, ddraw_surface_generation(s->id), rect ? &r : nullptr, reason);
    // A GPU read can be refused for a while rather than for good: iOS denies
    // GPU work to a process in the background, and the command buffer of a
    // read the guest asked for around a background/foreground transition
    // completes with an error. The guest thread has nowhere to go until the
    // read succeeds, so ask again for up to a second before giving up.
    for (int attempt = 0; rc < 0 && attempt < 100; ++attempt) {
        os_sleep_us(10000);
        rc = host_d3d_make_coherent(&d, ddraw_surface_generation(s->id), rect ? &r : nullptr,
                                    reason);
    }
    if (rc < 0) {
        fprintf(stderr,
                "[host] coherence read failed for surface %u; refusing stale guest pixels\n",
                s->id);
        abort();
    }
}
void d3d_cpu_write(ComObj *s, const HostBlitRecord *r) {
    if (!s || !r)
        return;
    HostD3DSurface d;
    describe_surface(s, &d);
    host_d3d_prepare_cpu_write(&d, r->dst_generation, host_frame_current().id);
    host_d3d_apply_cpu(&d, r);
    for (int y = 0; y < r->h; ++y) {
        int x = 0;
        while (x < r->w) {
            while (x < r->w && r->coverage && !r->coverage[y * r->w + x])
                ++x;
            int start = x;
            while (x < r->w && (!r->coverage || r->coverage[y * r->w + x]))
                ++x;
            if (start < x)
                host_d3d_clean_pixels(
                    s->id, r->dst_generation,
                    {r->dst_x + start, r->dst_y + y, r->dst_x + x, r->dst_y + y + 1});
        }
    }
}

extern "C" int d3d_draw_inside_rect(const HostD3DDrawSnapshot *d, int32_t x0, int32_t y0,
                                    int32_t x1, int32_t y1) {
    return draw_inside(d, x0, y0, x1, y1);
}

// Read-only provenance seam: the resolver has already selected/filled the
// surface. Use the same handle table and content revision as DrawPrimitive.
extern "C" uint64_t host_sprite_frame_id() {
    return host_frame_current().id;
}
extern "C" uint32_t host_sprite_texture_revision(uint32_t handle) {
    ComObj *surface = object_for_handle(handle);
    return surface ? ddraw_surface_revision(surface->id) : 0;
}

uint32_t d3d_render_target_id() {
    return g_render_target;
}
