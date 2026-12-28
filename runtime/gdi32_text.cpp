// Text for guest canvases: a TrueType face the program registered when its font
// names one, the bundled stand-in when it names a Windows interface face, else
// fixed 8x16 bitmap cells. No host font services or guest
// pointers escape this file; callbacks receive temporary guest-heap records.
#include "codepage.h"
#include "user32_internal.h"
#include "gdi32_internal.h"
#include <cstdlib>
#include "../platform/os.h"
#include "gdi32_font8x16.h"
#include "gdi32_truetype.h"
#include "memory.h"
#include "win32.h"
#include <algorithm>
#include <cctype>
#include <functional>
#include <map>
#include <cstring>
#include <climits>
using namespace gdi;
namespace {
uint32_t font_word(const Object &font, int offset) {
    uint32_t v;
    memcpy(&v, font.logfont.data() + offset, 4);
    return v;
}
int32_t font_scale(uint32_t dc) {
    auto *d = dc_of(dc);
    auto it = objects().find(d ? d->font : 0);
    int64_t height = it == objects().end() ? 16 : int32_t(font_word(it->second, 0));
    return int32_t(std::max<int64_t>(1, std::abs(height) / 16));
}
void create_font(X86 *c) {
    uint32_t p = arg(c, 0);
    if (!p || !gm_valid(p, 92)) {
        set_eax(c, 0);
        return;
    }
    Object font;
    font.kind = Object::Font;
    memcpy(font.logfont.data(), g_mem + p, 92);
    set_eax(c, make_object(font));
}
// LOGFONTA is LOGFONTW with a 32-byte face name: widened into the same object.
void create_font_a(X86 *c) {
    uint32_t p = arg(c, 0);
    if (!p || !gm_valid(p, 60)) {
        set_eax(c, 0);
        return;
    }
    Object font;
    font.kind = Object::Font;
    memcpy(font.logfont.data(), g_mem + p, 28);
    for (uint32_t i = 0; i < 32; ++i) {
        uint16_t ch = g_mem[p + 28 + i];
        memcpy(font.logfont.data() + 28 + i * 2, &ch, 2);
    }
    set_eax(c, make_object(font));
}
// CreateFontA takes the LOGFONTA fields as fourteen arguments: five DWORDs,
// eight BYTEs and the face name, packed here the way create_font_a does.
void create_font_args_a(X86 *c) {
    Object font;
    font.kind = Object::Font;
    for (int i = 0; i < 5; ++i) {
        uint32_t v = arg(c, i);
        memcpy(font.logfont.data() + i * 4, &v, 4);
    }
    for (int i = 0; i < 8; ++i)
        font.logfont[20 + i] = uint8_t(arg(c, 5 + i));
    uint32_t face = arg(c, 13);
    for (uint32_t i = 0; face && i < 31 && gm_valid(face + i, 1) && g_mem[face + i]; ++i) {
        uint16_t ch = g_mem[face + i];
        memcpy(font.logfont.data() + 28 + i * 2, &ch, 2);
    }
    set_eax(c, make_object(font));
}
// TEXTMETRICW is 60 bytes on x86: eleven DWORDs, four UTF-16
// characters, five BYTE fields and three bytes of trailing padding.
void metrics(uint32_t out, int32_t scale, uint32_t weight) {
    memset(g_mem + out, 0, 60);
    wr32(out, 16u * scale);
    wr32(out + 4, 13u * scale);
    wr32(out + 8, 3u * scale);
    wr32(out + 20, 8u * scale);
    wr32(out + 24, 8u * scale);
    wr32(out + 28, weight);
    wr32(out + 36, 96);
    wr32(out + 40, 96);
    wr16(out + 44, 32);
    wr16(out + 46, 127);
    wr16(out + 48, '?');
    wr16(out + 50, ' ');
    wr8(out + 55, 0x30);
    wr8(out + 56, 0);
}
// All wide text entry points share these bitmap glyphs and DC colour/clip rules.
// The cells hold ASCII only. A Latin-1 letter (French text: é, è, ê, à, ç)
// is its base letter with the accent drawn over it, or under it for the
// cedilla: "A" plus a kind, 1 grave, 2 acute, 3 circumflex, 4 diaeresis,
// 5 tilde, 6 ring, 7 cedilla. Anything else is still '?'.
struct Accented {
    char base;
    uint8_t mark;
};
Accented latin1(uint32_t ch) {
    static const char *const bases =
        "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    static const uint8_t marks[64] = {1, 2, 3, 5, 4, 6, 0, 7, 1, 2, 3, 4, 1, 2, 3, 4,
                                      0, 5, 1, 2, 3, 5, 4, 0, 0, 1, 2, 3, 4, 2, 0, 0,
                                      1, 2, 3, 5, 4, 6, 0, 7, 1, 2, 3, 4, 1, 2, 3, 4,
                                      0, 5, 1, 2, 3, 5, 4, 0, 0, 1, 2, 3, 4, 2, 0, 4};
    if (ch < 0xc0 || ch > 0xff)
        return {'?', 0};
    return {bases[ch - 0xc0], marks[ch - 0xc0]};
}
// The accent's pixels in an 8x16 cell: rows from the top (0..2) for a mark
// above, 14..15 for the cedilla; bit 7 is the leftmost column.
bool accent_pixel(uint8_t mark, bool capital, int64_t row, int64_t col) {
    if (!mark)
        return false;
    const uint8_t bit = uint8_t(0x80 >> col);
    if (mark == 7)
        return (row == 14 && (bit & 0x10)) || (row == 15 && (bit & 0x30));
    const int64_t top = capital ? 0 : 2; // a capital leaves only its first rows
    static const uint8_t shapes[6][2] = {{0x20, 0x10}, {0x08, 0x10}, {0x10, 0x28},
                                         {0x28, 0x00}, {0x34, 0x58}, {0x10, 0x28}};
    if (row < top || row > top + 1)
        return false;
    return shapes[mark - 1][row - top] & bit;
}
void glyph(uint32_t hdc, int64_t x, int64_t y, uint32_t ch, bool underline = false) {
    auto *dc = dc_of(hdc);
    uint8_t mark = 0;
    if (ch >= 0xc0 && ch <= 0xff) {
        Accented a = latin1(ch);
        ch = uint8_t(a.base);
        mark = a.mark;
    }
    if (ch < 32 || ch > 127)
        ch = '?';
    const bool capital = ch >= 'A' && ch <= 'Z';
    int64_t scale = font_scale(hdc), width = 8 * scale, height = 16 * scale;
    Rect clip = clip_box(hdc);
    uint32_t fg = argb(dc->text_color), bg = argb(dc->bk_color);
    for (int64_t yy = std::max<int64_t>(y, clip.t); yy < std::min<int64_t>(y + height, clip.b);
         ++yy)
        for (int64_t xx = std::max<int64_t>(x, clip.l); xx < std::min<int64_t>(x + width, clip.r);
             ++xx) {
            const int64_t row_index = (yy - y) / scale, col = (xx - x) / scale;
            uint8_t row = recomp_font::font8x16[ch - 32][size_t(row_index)];
            // A lower-case letter's accent replaces its top rows, which are empty.
            if (mark && mark != 7 && row_index < (capital ? 2 : 4))
                row = 0;
            if ((row & (0x80 >> col)) || accent_pixel(mark, capital, row_index, col) ||
                (underline && yy - y >= 14 * scale))
                write_pixel(hdc, xx, yy, fg);
            else if (dc->bk_mode == 2)
                write_pixel(hdc, xx, yy, bg);
        }
}
// How one DC's text is measured and drawn: from the registered TrueType face
// its font names, or from the bitmap cells.
struct Pen {
    const TrueTypeFace *face = nullptr;
    double scale = 0;
    int64_t cells = 1;
    TrueTypeMetrics metrics;
    int64_t advance(uint32_t ch) const {
        return face ? truetype_advance(face, scale, ch) : 8 * cells;
    }
    int64_t height() const {
        return face ? metrics.height : 16 * cells;
    }
    void draw(uint32_t hdc, int64_t x, int64_t y, uint32_t ch, bool underline) const {
        if (!face) {
            glyph(hdc, x, y, ch, underline);
            return;
        }
        auto *dc = dc_of(hdc);
        if (!dc)
            return;
        const uint32_t fg = argb(dc->text_color) & 0xffffffu;
        const int64_t width = advance(ch);
        if (dc->bk_mode == 2)
            fill(hdc, {int32_t(x), int32_t(y), int32_t(x + width), int32_t(y + metrics.height)},
                 argb(dc->bk_color));
        const TrueTypeGlyph &g = truetype_glyph(face, scale, ch);
        const int64_t baseline = y + metrics.ascent;
        for (int32_t j = 0; j < g.h; ++j)
            for (int32_t i = 0; i < g.w; ++i)
                if (uint8_t cover = g.coverage[size_t(j) * size_t(g.w) + size_t(i)])
                    write_pixel(hdc, x + g.x + i, baseline + g.y + j, (uint32_t(cover) << 24) | fg,
                                true);
        if (underline)
            for (int64_t yy = baseline + 1;
                 yy <= baseline + std::max<int64_t>(1, metrics.height / 16); ++yy)
                for (int64_t xx = x; xx < x + width; ++xx)
                    write_pixel(hdc, xx, yy, 0xff000000u | fg);
    }
};
Pen pen_of(uint32_t hdc) {
    Pen pen;
    pen.cells = font_scale(hdc);
    auto *dc = dc_of(hdc);
    auto it = objects().find(dc ? dc->font : 0);
    if (it == objects().end() || it->second.kind != Object::Font)
        return pen;
    std::string family;
    for (size_t i = 0; i < 32; ++i) {
        uint16_t unit =
            uint16_t(it->second.logfont[28 + 2 * i] | (it->second.logfont[29 + 2 * i] << 8));
        if (!unit)
            break;
        family.push_back(unit < 128 ? char(unit) : '?');
    }
    if (family.empty())
        return pen;
    pen.face = truetype_find(family);
    if (!pen.face) {
        // A face every Windows has and the program never supplied: what it
        // gets with no font of its own set, from the VCL's default font.
        const int32_t weight = int32_t(font_word(it->second, 16));
        pen.face = truetype_windows_substitute(family, weight);
        if (pen.face)
            log_once(("gdi-font:" + family).c_str(),
                     "gdi: \"%s\" is a Windows font the program did not register; drawing it "
                     "with the bundled Open Sans",
                     family.c_str());
    }
    if (!pen.face)
        return pen;
    pen.scale = truetype_scale(pen.face, int32_t(font_word(it->second, 0)));
    pen.metrics = truetype_metrics(pen.face, pen.scale);
    return pen;
}
void get_metrics(X86 *c) {
    auto *dc = dc_of(arg(c, 0));
    uint32_t out = arg(c, 1);
    if (!dc || !out || !gm_valid(out, 60)) {
        set_eax(c, 0);
        return;
    }
    auto font = objects().find(dc->font);
    uint32_t weight = font == objects().end() ? 400 : font_word(font->second, 16);
    if (!weight)
        weight = 400;
    metrics(out, font_scale(arg(c, 0)), weight);
    const Pen pen = pen_of(arg(c, 0));
    if (pen.face) {
        wr32(out, uint32_t(pen.metrics.height));
        wr32(out + 4, uint32_t(pen.metrics.ascent));
        wr32(out + 8, uint32_t(pen.metrics.descent));
        wr32(out + 12, uint32_t(pen.metrics.internal));
        wr32(out + 20, uint32_t(pen.metrics.average));
        wr32(out + 24, uint32_t(pen.metrics.maximum));
    }
    set_eax(c, 1);
}
void extent(X86 *c) {
    uint32_t dc = arg(c, 0), text = arg(c, 1), n = arg(c, 2), out = arg(c, 3);
    if (!dc_of(dc) || !out || !gm_valid(out, 8) || n > GUEST_SIZE / 2 ||
        (n && (!text || !gm_valid(text, n * 2)))) {
        set_eax(c, 0);
        return;
    }
    const Pen pen = pen_of(dc);
    uint64_t width = 0;
    for (uint32_t i = 0; i < n; ++i)
        width += uint64_t(pen.advance(rd16(text + 2 * i)));
    if (width > INT_MAX) {
        set_eax(c, 0);
        return;
    }
    wr32(out, uint32_t(width));
    wr32(out + 4, uint32_t(pen.height()));
    set_eax(c, 1);
}
// GetCharWidthA(dc, first, last, widths): each Windows-1252 character's advance.
void char_width_a(X86 *c) {
    uint32_t first = arg(c, 1), last = arg(c, 2), out = arg(c, 3);
    if (last < first || last > 0xff || !out || !gm_valid(out, (last - first + 1) * 4)) {
        set_eax(c, 0);
        return;
    }
    const Pen pen = pen_of(arg(c, 0));
    for (uint32_t ch = first; ch <= last; ++ch)
        wr32(out + 4 * (ch - first), uint32_t(pen.advance(cp1252_high(uint8_t(ch)))));
    set_eax(c, 1);
}
// GetTextFaceA(dc, size, name): the selected font's family, or the system
// font's when none is selected; the length copied with its terminator.
void text_face_a(X86 *c) {
    auto *dc = dc_of(arg(c, 0));
    auto it = objects().find(dc ? dc->font : 0);
    std::string family;
    if (it != objects().end() && it->second.kind == Object::Font)
        for (size_t i = 0; i < 32; ++i) {
            uint16_t unit =
                uint16_t(it->second.logfont[28 + 2 * i] | (it->second.logfont[29 + 2 * i] << 8));
            if (!unit)
                break;
            family.push_back(unit < 256 ? char(unit) : '?');
        }
    if (family.empty())
        family = "System";
    uint32_t size = arg(c, 1), out = arg(c, 2);
    if (!out) {
        set_eax(c, uint32_t(family.size() + 1));
        return;
    }
    if (!size || !gm_valid(out, size)) {
        set_eax(c, 0);
        return;
    }
    uint32_t n = std::min<uint32_t>(uint32_t(family.size()), size - 1);
    memcpy(g_mem + out, family.data(), n);
    wr8(out + n, 0);
    set_eax(c, n + 1);
}
void text_out(X86 *c) {
    uint32_t hdc = arg(c, 0), flags = arg(c, 3), rp = arg(c, 4), text = arg(c, 5), n = arg(c, 6),
             dx = arg(c, 7);
    auto *dc = dc_of(hdc);
    int w, h;
    if (!dc || !dc_size(hdc, &w, &h) || n > GUEST_SIZE / 4 ||
        (n && (!text || !gm_valid(text, n * 2))) || (dx && !gm_valid(dx, n * 4)) ||
        ((flags & 6) && (!rp || !gm_valid(rp, 16)))) {
        set_eax(c, 0);
        return;
    }
    bool old_clipped = dc->clipped;
    std::vector<Rect> old_clip = dc->clip;
    Rect rect{};
    if (flags & 6)
        rect = {int32_t(rd32(rp)), int32_t(rd32(rp + 4)), int32_t(rd32(rp + 8)),
                int32_t(rd32(rp + 12))};
    if (flags & 4) {
        Rect cut = to_device(hdc, rect);
        std::vector<Rect> source = dc->clipped ? dc->clip : std::vector<Rect>{{0, 0, w, h}};
        dc->clip.clear();
        dc->clipped = true;
        for (Rect r : source) {
            Rect hit{std::max(r.l, cut.l), std::max(r.t, cut.t), std::min(r.r, cut.r),
                     std::min(r.b, cut.b)};
            if (hit.l < hit.r && hit.t < hit.b)
                dc->clip.push_back(hit);
        }
    }
    uint32_t bg = argb(dc->bk_color);
    if (flags & 2)
        fill(hdc, rect, bg);
    const Pen pen = pen_of(hdc);
    int64_t x = int32_t(arg(c, 1)), y = int32_t(arg(c, 2));
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t unit = rd16(text + 2 * i);
        pen.draw(hdc, x, y, unit, false);
        x += dx ? int32_t(rd32(dx + 4 * i)) : pen.advance(unit);
    }
    dc->clip = std::move(old_clip);
    dc->clipped = old_clipped;
    set_eax(c, 1);
}
// The fonts are kept, so a DC whose font names one of them draws with it. Data
// the rasterizer cannot read still gets a handle, as it always has here.
void memory_font(X86 *c) {
    uint32_t data = arg(c, 0), size = arg(c, 1), count = arg(c, 3);
    if (count && !gm_valid(count, 4)) {
        set_eax(c, 0);
        return;
    }
    uint32_t fonts =
        data && size && gm_valid(data, size) ? truetype_add_memory(g_mem + data, size) : 0;
    Object font;
    font.kind = Object::Font;
    uint32_t handle = make_object(font);
    if (count)
        wr32(count, std::max<uint32_t>(fonts, 1));
    set_eax(c, handle);
}
void enumerate(X86 *c) {
    uint32_t cb = arg(c, 2), param = arg(c, 3);
    if (!dc_of(arg(c, 0)) || !cb) {
        set_eax(c, 0);
        return;
    }
    uint32_t data = heap_alloc(92 + 60, true);
    if (!data) {
        set_eax(c, 0);
        return;
    }
    wr32(data, 16);
    wr32(data + 4, 8);
    wr32(data + 16, 400);
    wr8(data + 27, 0x30);
    gm_put_wstr(data + 28, "recomp", 32);
    metrics(data + 92, 1, 400);
    uint32_t result = guest_call(c, cb, data, data + 92, 1, param);
    heap_free(data);
    set_eax(c, result);
}
// EnumFontsA: the one font, as LOGFONTA and TEXTMETRICA (whose four
// characters are bytes, so the trailing BYTE fields sit 4 bytes earlier).
void enumerate_a(X86 *c) {
    uint32_t cb = arg(c, 2), param = arg(c, 3);
    if (!dc_of(arg(c, 0)) || !cb) {
        set_eax(c, 0);
        return;
    }
    uint32_t data = heap_alloc(60 + 60, true);
    if (!data) {
        set_eax(c, 0);
        return;
    }
    wr32(data, 16);
    wr32(data + 4, 8);
    wr32(data + 16, 400);
    wr8(data + 27, 0x30);
    gm_put_str(data + 28, "recomp", 32);
    uint32_t tm = data + 60;
    metrics(tm, 1, 400);
    wr8(tm + 44, 32);
    wr8(tm + 45, 127);
    wr8(tm + 46, '?');
    wr8(tm + 47, ' ');
    memmove(g_mem + tm + 48, g_mem + tm + 52, 5);
    memset(g_mem + tm + 53, 0, 7);
    uint32_t result = guest_call(c, cb, data, tm, 1, param);
    heap_free(data);
    set_eax(c, result);
}
// EnumFontFamiliesA(dc, family, proc, param): one call per family, with an
// ENUMLOGFONTA (LOGFONTA, full name, style) and a NEWTEXTMETRICA. The
// families are the ones every Windows installation has (text in the sans
// faces draws with the bundled stand-in, the rest with the 8x16 cells) and
// the TrueType ones the program registered. A named family is enumerated only
// when it is one of them. Director's
// Iml32.dll lists every family at start-up to build its font map.
void enumerate_families_a(X86 *c) {
    struct Family {
        const char *name;
        uint8_t pitch_family; // LOGFONT lfPitchAndFamily
        uint32_t type;        // RASTER_FONTTYPE 1, TRUETYPE_FONTTYPE 4
    };
    static const Family families[] = {
        {"Arial", 0x22, 4},  {"Courier New", 0x31, 4}, {"Times New Roman", 0x12, 4},
        {"Tahoma", 0x22, 4}, {"Verdana", 0x22, 4},     {"MS Sans Serif", 0x22, 1},
        {"System", 0x22, 1},
    };
    const uint32_t cb = arg(c, 2), param = arg(c, 3);
    // A null DC is the screen's: Director's text Xtra asks whether a font is
    // there with one, and takes a failure as "no such font".
    if ((arg(c, 0) && !dc_of(arg(c, 0))) || !cb) {
        set_eax(c, 0);
        return;
    }
    const std::string wanted = arg(c, 1) ? gm_str(arg(c, 1), 32) : std::string();
    // Then the TrueType families the program registered itself (a Director
    // cast's embedded fonts), each as the font names it.
    std::vector<std::string> registered = truetype_families();
    std::vector<Family> all(std::begin(families), std::end(families));
    for (const std::string &name : registered) {
        bool known = false;
        for (const Family &family : families)
            known = known || os_strcasecmp(name.c_str(), family.name) == 0;
        if (!known)
            all.push_back({name.c_str(), 0x02, 4}); // VARIABLE_PITCH, FF_DONTCARE
    }
    uint32_t result = 1;
    for (const Family &family : all) {
        if (arg(c, 1) && os_strcasecmp(wanted.c_str(), family.name) != 0 &&
            !(truetype_find(wanted) && truetype_find(wanted) == truetype_find(family.name)))
            continue;
        const uint32_t elf = heap_alloc(156 + 72, true), tm = elf + 156;
        if (!elf) {
            set_eax(c, 0);
            return;
        }
        wr32(elf, 16);
        wr32(elf + 4, 8);
        wr32(elf + 16, 400);
        wr8(elf + 26, family.type == 4 ? 4 : 2); // lfOutPrecision: OUT_TT or OUT_STRING
        wr8(elf + 27, family.pitch_family);
        gm_put_str(elf + 28, family.name, 32);
        gm_put_str(elf + 60, family.name, 64);
        gm_put_str(elf + 124, "Regular", 32);
        metrics(tm, 1, 400);
        // TEXTMETRICA's four characters are bytes: its trailing BYTE fields sit
        // 4 bytes earlier than TEXTMETRICW's, then NEWTEXTMETRIC's four DWORDs.
        wr8(tm + 44, 32);
        wr8(tm + 45, 255);
        wr8(tm + 46, '?');
        wr8(tm + 47, ' ');
        memmove(g_mem + tm + 48, g_mem + tm + 52, 5);
        wr8(tm + 51, (family.pitch_family & 0xf0) | (family.type == 4 ? 6 : 0) |
                         ((family.pitch_family & 3) == 2 ? 1 : 0));
        memset(g_mem + tm + 53, 0, 3);
        wr32(tm + 56, 0x20); // ntmFlags: NTM_REGULAR
        wr32(tm + 60, 2048);
        wr32(tm + 64, 16);
        wr32(tm + 68, 8);
        result = guest_call(c, cb, elf, tm, family.type, param);
        heap_free(elf);
        if (!result)
            break;
    }
    set_eax(c, result);
}
// The ANSI measuring calls Director's text Xtras make, on the same pen the
// wide calls draw with: each Windows-1252 byte is the character it encodes.
// GetTextExtentPoint32A(dc, text, count, size).
void extent_a(X86 *c) {
    const uint32_t text = arg(c, 1), n = arg(c, 2), out = arg(c, 3);
    if (!dc_of(arg(c, 0)) || !out || !gm_valid(out, 8) || n > 0x100000 ||
        (n && (!text || !gm_valid(text, n)))) {
        set_eax(c, 0);
        return;
    }
    const Pen pen = pen_of(arg(c, 0));
    int64_t width = 0;
    for (uint32_t i = 0; i < n; ++i)
        width += pen.advance(cp1252_high(rd8(text + i)));
    wr32(out, uint32_t(std::min<int64_t>(width, INT_MAX)));
    wr32(out + 4, uint32_t(pen.height()));
    set_eax(c, 1);
}
// GetTextExtentExPointA(dc, text, count, max, fit, dx, size): the extent, how
// many characters fit in `max` (when `fit` is asked for) and each prefix's
// width.
void extent_ex_a(X86 *c) {
    const uint32_t text = arg(c, 1), n = arg(c, 2), fit = arg(c, 4), dx = arg(c, 5),
                   out = arg(c, 6);
    const int64_t max = int32_t(arg(c, 3));
    if (!dc_of(arg(c, 0)) || !out || !gm_valid(out, 8) || n > 0x100000 ||
        (n && (!text || !gm_valid(text, n))) || (fit && !gm_valid(fit, 4)) ||
        (dx && !gm_valid(dx, n * 4))) {
        set_eax(c, 0);
        return;
    }
    const Pen pen = pen_of(arg(c, 0));
    int64_t width = 0;
    uint32_t fitted = 0;
    for (uint32_t i = 0; i < n; ++i) {
        width += pen.advance(cp1252_high(rd8(text + i)));
        if (width <= max)
            fitted = i + 1;
        if (dx)
            wr32(dx + 4 * i, uint32_t(std::min<int64_t>(width, INT_MAX)));
    }
    if (fit)
        wr32(fit, fitted);
    wr32(out, uint32_t(std::min<int64_t>(width, INT_MAX)));
    wr32(out + 4, uint32_t(pen.height()));
    set_eax(c, 1);
}
// GetCharABCWidthsFloatA(dc, first, last, abc): no overhang either side,
// the advance between.
void abc_widths_float_a(X86 *c) {
    const uint32_t first = arg(c, 1), last = arg(c, 2), out = arg(c, 3);
    if (!dc_of(arg(c, 0)) || last < first || last > 0xff || !out ||
        !gm_valid(out, (last - first + 1) * 12)) {
        set_eax(c, 0);
        return;
    }
    const Pen pen = pen_of(arg(c, 0));
    for (uint32_t ch = first; ch <= last; ++ch) {
        const float b = float(pen.advance(cp1252_high(uint8_t(ch)))), zero = 0;
        const uint32_t at = out + 12 * (ch - first);
        memcpy(g_mem + at, &zero, 4);
        memcpy(g_mem + at + 4, &b, 4);
        memcpy(g_mem + at + 8, &zero, 4);
    }
    set_eax(c, 1);
}
// GetKerningPairsA(dc, count, pairs): the kit's faces are drawn unkerned.
void kerning_pairs_a(X86 *c) {
    set_eax(c, 0);
}
// SetTextJustification(dc, extra, breaks): accepted. Text is drawn without
// the extra spacing; Director sets it to zero around each line it measures.
void text_justification(X86 *c) {
    set_eax(c, dc_of(arg(c, 0)) ? 1 : 0);
}
// A program's own TrueType file, installed the Windows 3.1 way: a .FOT that
// names the .TTF (CreateScalableFontResource), then AddFontResource of the
// .FOT. Director's Font Xtra installs every font embedded in a cast so -
// Physicus's text is MetaPlusBook-Roman, which Arial stood in for, wider,
// until the font registered. The .FOT written here only names the .TTF;
// AddFontResource reads either.
std::map<std::string, std::string> &font_resources() { // lower-case .FOT -> .TTF
    static std::map<std::string, std::string> m;
    return m;
}
std::string lower_path(std::string s) {
    for (char &ch : s)
        ch = char(std::tolower(uint8_t(ch)));
    return s;
}
constexpr char FOT_MAGIC[] = "recomp .FOT for ";
// CreateScalableFontResourceA(hidden, fot, ttf, path): the .TTF must be
// there; `path`, when given, is the directory of a bare .TTF name.
void scalable_font_resource(X86 *c) {
    const uint32_t fot = arg(c, 1), ttf = arg(c, 2), dir = arg(c, 3);
    if (!fot || !ttf) {
        set_eax(c, 0);
        return;
    }
    std::string font = gm_str(ttf, 260);
    if (dir && !gm_str(dir, 260).empty()) {
        std::string base = gm_str(dir, 260);
        if (base.back() != '\\' && base.back() != '/')
            base.push_back('\\');
        font = base + font;
    }
    const std::string resource = gm_str(fot, 260);
    if (win32_host_path_op(font, WIN32_FILE_READ).empty()) {
        set_eax(c, 0);
        return;
    }
    // The .FOT on disk is a courtesy (a program may delete it); the mapping is
    // what AddFontResource reads.
    const std::string out = win32_host_path_op(resource, WIN32_FILE_WRITE);
    if (FILE *f = out.empty() ? nullptr : fopen(out.c_str(), "wb")) {
        fputs(FOT_MAGIC, f);
        fputs(font.c_str(), f);
        fclose(f);
    }
    font_resources()[lower_path(resource)] = font;
    set_eax(c, 1);
}
// AddFontResourceA(file): a .FOT made above, or a .TTF, registers its faces;
// anything else (a .FON) is taken and not read, and text in it keeps the
// stand-in. The answer is the number of fonts added, at least 1 for a file
// that is there.
void add_font_file(X86 *c) {
    const std::string name = arg(c, 0) ? gm_str(arg(c, 0), 260) : std::string();
    const std::string host = win32_host_path_op(name, WIN32_FILE_READ);
    auto it = font_resources().find(lower_path(name));
    if (name.empty() || (host.empty() && it == font_resources().end())) {
        set_eax(c, 0);
        return;
    }
    std::string font = name;
    std::vector<uint8_t> bytes;
    auto read = [&](const std::string &path, std::vector<uint8_t> *out) {
        FILE *f = fopen(path.c_str(), "rb");
        if (!f)
            return false;
        uint8_t buf[65536];
        size_t got;
        while ((got = fread(buf, 1, sizeof buf, f)) > 0 && out->size() < (64u << 20))
            out->insert(out->end(), buf, buf + got);
        fclose(f);
        return true;
    };
    if (it != font_resources().end()) {
        font = it->second;
    } else if (!host.empty() && read(host, &bytes) && bytes.size() > sizeof FOT_MAGIC - 1 &&
               !memcmp(bytes.data(), FOT_MAGIC, sizeof FOT_MAGIC - 1)) {
        font.assign(bytes.begin() + (sizeof FOT_MAGIC - 1), bytes.end());
    }
    bytes.clear();
    const std::string ttf = win32_host_path_op(font, WIN32_FILE_READ);
    uint32_t added = 0;
    if (!ttf.empty() && read(ttf, &bytes) && bytes.size() >= 12 &&
        (!memcmp(bytes.data(), "\0\1\0\0", 4) || !memcmp(bytes.data(), "true", 4) ||
         !memcmp(bytes.data(), "ttcf", 4) || !memcmp(bytes.data(), "OTTO", 4))) {
        // The same font installed again (each movie that uses it) is the
        // face already registered.
        static std::map<size_t, size_t> installed; // hash -> size
        const size_t hash = std::hash<std::string>()(std::string(bytes.begin(), bytes.end()));
        auto seen = installed.find(hash);
        if (seen != installed.end() && seen->second == bytes.size())
            added = 1;
        else if ((added = truetype_add_memory(bytes.data(), bytes.size())) != 0)
            installed[hash] = bytes.size();
    }
    set_eax(c, std::max<uint32_t>(added, 1));
}
// RemoveFontResourceA: the faces stay registered; a font removed and added
// again is the same font.
void font_file(X86 *c) {
    set_eax(c, 1);
}
// ExtTextOutA and TextOutA: the Windows-1252 text widened for ExtTextOutW.
void text_out_ansi(X86 *c, uint32_t x, uint32_t y, uint32_t flags, uint32_t rect, uint32_t text,
                   uint32_t n, uint32_t dx) {
    std::string utf8 = cp1252_to_utf8(gm_str(text, std::min<uint32_t>(n, 0x8000)));
    utf8.resize(std::min<size_t>(utf8.size(), 0x10000));
    const uint32_t units = user32::wide_units(utf8);
    uint32_t wide = heap_alloc(units * 2 + 2, true);
    if (!wide && units) {
        set_eax(c, 0);
        return;
    }
    if (units)
        gm_put_wstr(wide, utf8, units + 1);
    X86 t = *c;
    t.r[R_ESP] = c->r[R_ESP] - 64;
    const uint32_t args[8] = {arg(c, 0), x, y, flags, rect, wide, units, dx};
    for (uint32_t i = 0; i < 8; ++i)
        wr32(t.r[R_ESP] + 4 + 4 * i, args[i]);
    text_out(&t);
    if (wide)
        heap_free(wide);
    set_eax(c, t.r[R_EAX]);
}
void text_out_a(X86 *c) {
    text_out_ansi(c, arg(c, 1), arg(c, 2), 0, 0, arg(c, 3), arg(c, 4), 0);
}
void ext_text_out_a(X86 *c) {
    text_out_ansi(c, arg(c, 1), arg(c, 2), arg(c, 3), arg(c, 4), arg(c, 5), arg(c, 6), arg(c, 7));
}
void unsupported(X86 *c) {
    set_eax(c, 0);
}
} // namespace
namespace gdi {
// DrawText's basic VCL layout uses the same fixed font as ExtTextOutW.
// Measurement must use that font too; CALCRECT never mutates canvas pixels.
uint32_t draw_text(uint32_t hdc, uint32_t text, uint32_t count, uint32_t rp, uint32_t flags) {
    auto *dc = dc_of(hdc);
    if (recomp_env("TRACE_GDI")) {
        int dw = -1, dh = -1;
        dc_size(hdc, &dw, &dh);
        LOGW("gdi: DrawText hdc=%08x(%dx%d)%s flags=%08x \"%s\"", hdc, dw, dh,
             dc ? "" : " NO SUCH DC", flags, gm_wstr(text, 64).c_str());
    }
    if (!dc || !rp || !gm_valid(rp, 16) || !text)
        return 0;
    if (count == UINT32_MAX) {
        count = 0;
        while (uint64_t(text) + 2ull * count + 2 <= GUEST_SIZE && gm_valid(text + count * 2, 2) &&
               rd16(text + count * 2))
            ++count;
    }
    if (!count || count > GUEST_SIZE / 2 || !gm_valid(text, count * 2))
        return 0;
    Rect rect{int32_t(rd32(rp)), int32_t(rd32(rp + 4)), int32_t(rd32(rp + 8)),
              int32_t(rd32(rp + 12))};
    const Pen pen = pen_of(hdc);
    const int64_t ch = pen.height();
    struct Cell {
        uint16_t ch;
        bool underline;
    };
    std::vector<std::vector<Cell>> lines(1);
    auto width_of = [&](const std::vector<Cell> &line) {
        int64_t width = 0;
        for (Cell cell : line)
            width += pen.advance(cell.ch);
        return width;
    };
    bool prefix = false;
    for (uint32_t i = 0; i < count; ++i) {
        uint16_t unit = rd16(text + 2 * i);
        if (!(flags & 0x800) && unit == '&') { // DT_NOPREFIX
            if (i + 1 < count && rd16(text + 2 * (i + 1)) == '&')
                ++i;
            else {
                prefix = true;
                continue;
            }
        }
        if (unit == '\r' || unit == '\n') {
            if (unit == '\r' && i + 1 < count && rd16(text + 2 * (i + 1)) == '\n')
                ++i;
            if (!(flags & 0x20)) {
                lines.emplace_back();
                prefix = false;
                continue;
            }
            unit = ' ';
        }
        if (unit == '\t' && (flags & 0x40)) {
            size_t spaces = 8 - lines.back().size() % 8;
            lines.back().insert(lines.back().end(), spaces, Cell{' ', false});
        } else
            lines.back().push_back({unit, prefix && !(flags & 0x100000)});
        prefix = false;
    }
    if ((flags & 0x10) && !(flags & 0x20) && rect.r > rect.l) { // DT_WORDBREAK
        const int64_t limit = int64_t(rect.r) - rect.l;
        for (size_t i = 0; i < lines.size(); ++i) {
            auto &line = lines[i];
            size_t cols = 0; // how many characters fit the width
            for (int64_t used = 0; cols < line.size(); ++cols) {
                used += pen.advance(line[cols].ch);
                if (used > limit)
                    break;
            }
            if (!cols || cols >= line.size())
                continue;
            size_t split = std::min(cols, line.size() - 1);
            while (split && line[split].ch != ' ')
                --split;
            if (!split) { // A long word is never split in the middle.
                split = cols;
                while (split < line.size() && line[split].ch != ' ')
                    ++split;
            }
            if (split < line.size()) {
                std::vector<Cell> tail(line.begin() + split + 1, line.end());
                line.resize(split);
                lines.insert(lines.begin() + i + 1, std::move(tail));
            }
        }
    }
    int64_t height = ch * lines.size(), maxwidth = 0;
    for (const auto &line : lines)
        maxwidth = std::max(maxwidth, width_of(line));
    if (height > INT_MAX || maxwidth > INT_MAX)
        return 0;
    if (flags & 0x400) {
        wr32(rp + 8, uint32_t(int64_t(rect.l) + maxwidth));
        wr32(rp + 12, uint32_t(int64_t(rect.t) + height));
        return uint32_t(height);
    }
    int w, h;
    if (!dc_size(hdc, &w, &h))
        return 0;
    bool old_clipped = dc->clipped;
    std::vector<Rect> old_clip = dc->clip;
    if (!(flags & 0x100)) { // DT_NOCLIP
        Rect cut = to_device(hdc, rect);
        std::vector<Rect> source = dc->clipped ? dc->clip : std::vector<Rect>{{0, 0, w, h}};
        dc->clip.clear();
        dc->clipped = true;
        for (Rect r : source) {
            Rect hit{std::max(r.l, cut.l), std::max(r.t, cut.t), std::min(r.r, cut.r),
                     std::min(r.b, cut.b)};
            if (hit.l < hit.r && hit.t < hit.b)
                dc->clip.push_back(hit);
        }
    }
    int64_t y = rect.t;
    if (flags & 0x20) {
        if (flags & 4)
            y += (int64_t(rect.b) - rect.t - height) / 2;
        else if (flags & 8)
            y = int64_t(rect.b) - height;
    }
    for (const auto &line : lines) {
        int64_t x = rect.l, width = width_of(line);
        if (flags & 1)
            x += (int64_t(rect.r) - rect.l - width) / 2;
        else if (flags & 2)
            x = int64_t(rect.r) - width;
        for (Cell cell : line) {
            pen.draw(hdc, x, y, cell.ch, cell.underline);
            x += pen.advance(cell.ch);
        }
        y += ch;
    }
    dc->clip = std::move(old_clip);
    dc->clipped = old_clipped;
    return uint32_t(y - rect.t);
}
void register_text() {
#define G(n, a, f)                                                                                 \
    {                                                                                              \
        "GDI32.dll", n, a, f                                                                       \
    }
    static const ImportShim shims[] = {G("CreateFontIndirectW", 1, create_font),
                                       G("CreateFontIndirectA", 1, create_font_a),
                                       G("CreateFontA", 14, create_font_args_a),
                                       G("EnumFontsA", 4, enumerate_a),
                                       G("EnumFontFamiliesA", 4, enumerate_families_a),
                                       G("SetTextJustification", 3, text_justification),
                                       G("GetTextExtentPoint32A", 4, extent_a),
                                       G("GetTextExtentExPointA", 7, extent_ex_a),
                                       G("GetCharABCWidthsFloatA", 4, abc_widths_float_a),
                                       G("GetKerningPairsA", 3, kerning_pairs_a),
                                       G("AddFontResourceA", 1, add_font_file),
                                       G("CreateScalableFontResourceA", 4, scalable_font_resource),
                                       G("RemoveFontResourceA", 1, font_file),
                                       G("CopyEnhMetaFileA", 2, unsupported),
                                       G("ExtTextOutW", 8, text_out),
                                       G("ExtTextOutA", 8, ext_text_out_a),
                                       G("TextOutA", 5, text_out_a),
                                       G("GetTextExtentPoint32W", 4, extent),
                                       G("GetTextExtentPointW", 4, extent),
                                       G("GetCharWidthA", 4, char_width_a),
                                       G("GetTextFaceA", 3, text_face_a),
                                       G("GetTextMetricsW", 2, get_metrics),
                                       G("AddFontMemResourceEx", 4, memory_font),
                                       G("EnumFontsW", 4, enumerate),
                                       G("EnumFontFamiliesExW", 5, enumerate),
                                       G("CreateEnhMetaFileW", 4, unsupported),
                                       G("CreateEnhMetaFileA", 4, unsupported),
                                       G("CloseEnhMetaFile", 1, unsupported),
                                       G("DeleteEnhMetaFile", 1, unsupported),
                                       G("GetEnhMetaFileW", 1, unsupported),
                                       G("GetEnhMetaFileA", 1, unsupported),
                                       G("GetEnhMetaFileBits", 3, unsupported),
                                       G("GetEnhMetaFileHeader", 3, unsupported),
                                       G("GetEnhMetaFileDescriptionW", 3, unsupported),
                                       G("GetEnhMetaFileDescriptionA", 3, unsupported),
                                       G("GetEnhMetaFilePaletteEntries", 3, unsupported),
                                       G("GetEnhMetaFilePixelFormat", 3, unsupported),
                                       G("SetEnhMetaFileBits", 2, unsupported),
                                       G("SetWinMetaFileBits", 4, unsupported),
                                       G("GetWinMetaFileBits", 5, unsupported),
                                       G("PlayEnhMetaFile", 3, unsupported),
                                       G("CopyEnhMetaFileW", 2, unsupported),
                                       G("CreateDCW", 4, unsupported),
                                       G("CreateICW", 4, unsupported),
                                       G("StartDocW", 2, unsupported),
                                       G("EndDoc", 1, unsupported),
                                       G("StartPage", 1, unsupported),
                                       G("EndPage", 1, unsupported),
                                       G("AbortDoc", 1, unsupported),
                                       G("SetAbortProc", 2, unsupported)};
#undef G
    imports_register(shims, sizeof(shims) / sizeof(shims[0]));
}
} // namespace gdi
