// The system BUTTON, EDIT and COMBOBOX controls. A program that subclasses
// them - the VCL's TButton, TBitBtn, TEdit and TComboBox do, through
// GetClassInfo - forwards every message it leaves unhandled to the class's own
// window procedure, which is where a control draws itself, takes typing and
// clicks, and tells its parent through WM_COMMAND. Without the classes the
// subclass falls back to DefWindowProc and the control is an empty hole.
//
// The drawing is plain Windows 95: grey 3D buttons, white edit fields. A
// drop-down combo box opens its list as a popup window of its own under it.
#include "codepage.h"
#include "memory.h"
#include "user32_internal.h"
#include <algorithm>
#include <climits>
#include <map>

namespace user32 {
namespace {
// GetSysColor values the controls draw with (COLORREF, 0x00bbggrr).
constexpr uint32_t kFace = 0xc0c0c0, kShadow = 0x808080, kLight = 0xffffff, kDark = 0x000000,
                   kWindow = 0xffffff, kText = 0x000000, kGrey = 0x808080, kHighlight = 0x800000,
                   kHighlightText = 0xffffff;

uint32_t pixel_of(uint32_t colorref) {
    return 0xff000000u | (colorref & 0xff) << 16 | (colorref & 0xff00) | (colorref >> 16 & 0xff);
}
void fill_rect(uint32_t hdc, int32_t l, int32_t t, int32_t r, int32_t b, uint32_t colorref) {
    if (l < r && t < b)
        gdi::fill(hdc, {l, t, r, b}, pixel_of(colorref));
}
// A 3D edge: `outer_tl`/`outer_br` for the outer line, the inner one inside it.
void edge(uint32_t hdc, int32_t w, int32_t h, uint32_t tl, uint32_t br, uint32_t inner_tl,
          uint32_t inner_br) {
    fill_rect(hdc, 0, 0, w, 1, tl);
    fill_rect(hdc, 0, 0, 1, h, tl);
    fill_rect(hdc, 0, h - 1, w, h, br);
    fill_rect(hdc, w - 1, 0, w, h, br);
    fill_rect(hdc, 1, 1, w - 1, 2, inner_tl);
    fill_rect(hdc, 1, 1, 2, h - 1, inner_tl);
    fill_rect(hdc, 1, h - 2, w - 1, h - 1, inner_br);
    fill_rect(hdc, w - 2, 1, w - 1, h - 1, inner_br);
}

// A DC for painting the window, or the one WM_PAINT/WM_PRINTCLIENT passed,
// with the control's font selected while it lasts.
struct Canvas {
    uint32_t hwnd = 0, hdc = 0, into = 0, saved_font = 0;
    uint32_t saved_text = 0, saved_bk = 0;
    int saved_mode = 0;
    Canvas(uint32_t window, uint32_t given) : hwnd(window), into(given) {
        Window *w = find_window(hwnd);
        if (!w)
            return;
        if (!into)
            w->update_pending = false; // painting validates, as BeginPaint does
        hdc = into ? into : gdi_window_dc(hwnd);
        if (auto *dc = gdi::dc_of(hdc)) {
            saved_font = dc->font;
            saved_text = dc->text_color;
            saved_bk = dc->bk_color;
            saved_mode = dc->bk_mode;
            if (w->font)
                dc->font = w->font;
            dc->bk_mode = 1; // TRANSPARENT
        } else
            hdc = 0;
    }
    ~Canvas() {
        if (auto *dc = gdi::dc_of(hdc)) {
            dc->font = saved_font;
            dc->text_color = saved_text;
            dc->bk_color = saved_bk;
            dc->bk_mode = saved_mode;
        }
        if (hdc && !into)
            gdi_release_window_dc(hwnd, hdc);
    }
    void text_color(uint32_t colorref) {
        if (auto *dc = gdi::dc_of(hdc))
            dc->text_color = colorref;
    }
};

// DrawText on UTF-8 text; DT_CALCRECT's width when `measure`.
int32_t text(uint32_t hdc, const std::string &s, int32_t l, int32_t t, int32_t r, int32_t b,
             uint32_t flags, bool measure = false) {
    uint32_t units = s.empty() ? 0 : wide_units(s);
    if (!hdc || !units || units > (UINT32_MAX - 32) / 2)
        return 0;
    uint32_t block = heap_alloc(16 + 2 * (units + 1), true);
    if (!block)
        return 0;
    wr32(block, uint32_t(l));
    wr32(block + 4, uint32_t(t));
    wr32(block + 8, uint32_t(r));
    wr32(block + 12, uint32_t(b));
    gm_put_wstr(block + 16, s, units + 1);
    gdi::draw_text(hdc, block + 16, units, block, flags | (measure ? 0x400 : 0));
    int32_t width = int32_t(rd32(block + 8)) - l;
    heap_free(block);
    return width;
}
constexpr uint32_t kCenter = 1, kRight = 2, kVCenter = 4, kSingle = 0x20, kNoPrefix = 0x800;

void notify(X86 *c, uint32_t hwnd, uint32_t code) {
    Window *w = find_window(hwnd);
    if (!w || !w->parent)
        return;
    uint32_t parent = w->parent, id = w->id;
    host_dispatch_to_wndproc(c, parent, 0x0111 /* WM_COMMAND */, (code << 16) | (id & 0xffff),
                             hwnd);
}
void invalidate(uint32_t hwnd) {
    if (Window *w = find_window(hwnd))
        w->update_pending = true;
}
// The parent's WM_CTLCOLOR* answer: the brush's colour, or `fallback`.
uint32_t parent_background(X86 *c, uint32_t hwnd, uint32_t msg, uint32_t hdc, uint32_t fallback) {
    Window *w = find_window(hwnd);
    if (!w || !w->parent)
        return fallback;
    uint32_t brush = host_dispatch_to_wndproc(c, w->parent, msg, hdc, hwnd), pixel;
    if (brush && any_brush_color(brush, &pixel))
        return (pixel & 0xff) << 16 | (pixel & 0xff00) | (pixel >> 16 & 0xff);
    return fallback;
}
void set_capture_to(X86 *c, uint32_t hwnd) {
    guest_call(c, imports_resolve("USER32.dll", hwnd ? "SetCapture" : "ReleaseCapture"), hwnd);
}
bool focused(X86 *c, uint32_t hwnd) {
    return guest_call(c, imports_resolve("USER32.dll", "GetFocus")) == hwnd;
}
// Messages every control handles alike; true when this one was.
bool common(X86 *c, Window *w, uint32_t msg) {
    switch (msg) {
    case 0x0030: // WM_SETFONT
        if (w) {
            w->font = arg(c, 2);
            if (arg(c, 3))
                w->update_pending = true;
        }
        set_eax(c, 0);
        return true;
    case 0x0031: // WM_GETFONT
        set_eax(c, w ? w->font : 0);
        return true;
    case 0x0007: // WM_SETFOCUS
    case 0x0008: // WM_KILLFOCUS
    case 0x000a: // WM_ENABLE
        if (w)
            w->update_pending = true;
        set_eax(c, 0);
        return true;
    case 0x0014: // WM_ERASEBKGND: the control paints all of itself
        set_eax(c, 1);
        return true;
    }
    return false;
}

// ---- BUTTON ---------------------------------------------------------------
struct ButtonState {
    uint32_t check = 0;  // BST_UNCHECKED / CHECKED / INDETERMINATE
    bool pushed = false; // BST_PUSHED: drawn pressed
    bool tracking = false;
};
std::map<uint32_t, ButtonState> buttons;

uint32_t button_kind(const Window *w) {
    return w ? w->style & 0xf : 0;
}
void paint_button(X86 *c, uint32_t hwnd, uint32_t into) {
    Window *w = find_window(hwnd);
    if (!w)
        return;
    const uint32_t kind = button_kind(w), id = w->id, style = w->style;
    const int32_t width = w->w, height = w->h;
    const bool enabled = w->enabled;
    const std::string caption = w->title_utf8;
    const ButtonState state = buttons[hwnd];
    const bool has_focus = focused(c, hwnd);
    Canvas canvas(hwnd, into);
    if (!canvas.hdc)
        return;
    if (kind == 0xb) { // BS_OWNERDRAW: the parent draws it from a DRAWITEMSTRUCT
        uint32_t item = heap_alloc(48, true);
        if (!item)
            return;
        uint32_t s = (state.pushed ? 1 : 0) | (enabled ? 0 : 4) | (has_focus ? 0x10 : 0);
        wr32(item, 4); // ODT_BUTTON
        wr32(item + 4, id);
        wr32(item + 12, 1); // ODA_DRAWENTIRE
        wr32(item + 16, s);
        wr32(item + 20, hwnd);
        wr32(item + 24, canvas.hdc);
        wr32(item + 36, uint32_t(width));
        wr32(item + 40, uint32_t(height));
        if (Window *p = find_window(w->parent))
            host_dispatch_to_wndproc(c, p->hwnd, 0x002b /* WM_DRAWITEM */, id, item);
        heap_free(item);
        return;
    }
    const uint32_t back =
        parent_background(c, hwnd, 0x0135 /* WM_CTLCOLORBTN */, canvas.hdc, kFace);
    canvas.text_color(enabled ? kText : kGrey);
    const uint32_t flags = style & 0x2000 ? 0x10 : kSingle; // BS_MULTILINE
    if (kind == 7) { // BS_GROUPBOX: a sunken frame with the caption on its top line
        fill_rect(canvas.hdc, 0, 0, width, height, back);
        int32_t tw = text(canvas.hdc, caption, 0, 0, width, height, kSingle, true);
        const int32_t top = 7;
        fill_rect(canvas.hdc, 0, top, width, top + 1, kShadow);
        fill_rect(canvas.hdc, 0, top, 1, height, kShadow);
        fill_rect(canvas.hdc, 0, height - 2, width, height - 1, kShadow);
        fill_rect(canvas.hdc, width - 2, top, width - 1, height, kShadow);
        fill_rect(canvas.hdc, 1, height - 1, width, height, kLight);
        fill_rect(canvas.hdc, width - 1, top, width, height, kLight);
        if (tw > 0) {
            fill_rect(canvas.hdc, 6, 0, 10 + tw, 15, back);
            text(canvas.hdc, caption, 8, 0, 8 + tw, 15, kSingle);
        }
        return;
    }
    const bool check = kind >= 2 && kind <= 6, radio = kind == 4 || kind == 9;
    if (check || radio) {
        fill_rect(canvas.hdc, 0, 0, width, height, back);
        const int32_t box = 13, by = (height - box) / 2;
        const bool left_text = style & 0x20; // BS_LEFTTEXT
        const int32_t bx = left_text ? width - box : 0;
        fill_rect(canvas.hdc, bx, by, bx + box, by + box,
                  enabled && !state.pushed ? kWindow : kFace);
        fill_rect(canvas.hdc, bx, by, bx + box, by + 1, kShadow);
        fill_rect(canvas.hdc, bx, by, bx + 1, by + box, kShadow);
        fill_rect(canvas.hdc, bx + 1, by + 1, bx + box - 1, by + 2, kDark);
        fill_rect(canvas.hdc, bx + 1, by + 1, bx + 2, by + box - 1, kDark);
        fill_rect(canvas.hdc, bx, by + box - 1, bx + box, by + box, kLight);
        fill_rect(canvas.hdc, bx + box - 1, by, bx + box, by + box, kLight);
        if (state.check) {
            const uint32_t mark = state.check == 2 || !enabled ? kGrey : kText;
            if (radio)
                fill_rect(canvas.hdc, bx + 4, by + 4, bx + box - 4, by + box - 4, mark);
            else
                for (int32_t i = 0; i < 7; ++i) { // a tick: down then up
                    int32_t x = bx + 3 + i, y = by + (i < 3 ? 5 + i : 9 - (i - 2));
                    fill_rect(canvas.hdc, x, y, x + 1, y + 3, mark);
                }
        }
        const int32_t tl = left_text ? 0 : box + 4, tr = left_text ? width - box - 4 : width;
        text(canvas.hdc, caption, tl, 0, tr, height, flags | kVCenter | (left_text ? kRight : 0));
        if (has_focus) {
            int32_t tw = text(canvas.hdc, caption, tl, 0, tr, height, kSingle, true);
            gdi_focus_rect(canvas.hdc, tl - 1, (height - 15) / 2, tl + tw + 1, (height + 15) / 2);
        }
        return;
    }
    // Push buttons; BS_DEFPUSHBUTTON (1) adds the black outline.
    fill_rect(canvas.hdc, 0, 0, width, height, kFace);
    int32_t inset = 0;
    if (kind == 1) {
        edge(canvas.hdc, width, height, kDark, kDark, kFace, kFace);
        inset = 1;
    }
    {
        // The bevel inside any outline, drawn on a shifted origin.
        int32_t l = inset, t = inset, r = width - inset, b = height - inset;
        if (state.pushed) {
            fill_rect(canvas.hdc, l, t, r, t + 1, kShadow);
            fill_rect(canvas.hdc, l, t, l + 1, b, kShadow);
            fill_rect(canvas.hdc, l, b - 1, r, b, kShadow);
            fill_rect(canvas.hdc, r - 1, t, r, b, kShadow);
        } else {
            fill_rect(canvas.hdc, l, t, r, t + 1, kLight);
            fill_rect(canvas.hdc, l, t, l + 1, b, kLight);
            fill_rect(canvas.hdc, l, b - 1, r, b, kDark);
            fill_rect(canvas.hdc, r - 1, t, r, b, kDark);
            fill_rect(canvas.hdc, l + 1, b - 2, r - 1, b - 1, kShadow);
            fill_rect(canvas.hdc, r - 2, t + 1, r - 1, b - 1, kShadow);
        }
    }
    const int32_t shift = state.pushed ? 1 : 0;
    text(canvas.hdc, caption, shift, shift, width + shift, height + shift,
         flags | kCenter | kVCenter);
    if (has_focus)
        gdi_focus_rect(canvas.hdc, 4, 4, width - 4, height - 4);
}
void click(X86 *c, uint32_t hwnd) {
    Window *w = find_window(hwnd);
    if (!w)
        return;
    const uint32_t kind = button_kind(w);
    auto &state = buttons[hwnd];
    if (kind == 3) // BS_AUTOCHECKBOX
        state.check = state.check ? 0 : 1;
    else if (kind == 6) // BS_AUTO3STATE
        state.check = (state.check + 1) % 3;
    else if (kind == 9) { // BS_AUTORADIOBUTTON: this one on, its group's others off
        state.check = 1;
        for (auto &kv : windows())
            if (kv.first != hwnd && kv.second.parent == w->parent && button_kind(&kv.second) == 9 &&
                buttons.count(kv.first) && buttons[kv.first].check) {
                buttons[kv.first].check = 0;
                kv.second.update_pending = true;
            }
    }
    w->update_pending = true;
    notify(c, hwnd, 0); // BN_CLICKED
}
void button_proc(X86 *c) {
    const uint32_t hwnd = arg(c, 0), msg = arg(c, 1), wp = arg(c, 2);
    Window *w = find_window(hwnd);
    if (common(c, w, msg))
        return;
    switch (msg) {
    case 0x0002: // WM_DESTROY
        buttons.erase(hwnd);
        break;
    case 0x000c: // WM_SETTEXT: the new caption has to be drawn
        def_window_proc(c, w && w->unicode);
        invalidate(hwnd);
        return;
    case 0x000f: // WM_PAINT
    case 0x0318: // WM_PRINTCLIENT
        paint_button(c, hwnd, msg == 0x000f ? 0 : wp);
        set_eax(c, 0);
        return;
    case 0x0087: { // WM_GETDLGCODE
        const uint32_t kind = button_kind(w);
        set_eax(c, kind == 1                ? 0x2010
                   : kind == 0              ? 0x2020
                   : kind == 4 || kind == 9 ? 0x2040
                                            : 0x2000);
        return;
    }
    case 0x0201: // WM_LBUTTONDOWN
    case 0x0203: // WM_LBUTTONDBLCLK
        if (w && button_kind(w) != 7) {
            guest_call(c, imports_resolve("USER32.dll", "SetFocus"), hwnd);
            auto &state = buttons[hwnd];
            state.pushed = state.tracking = true;
            set_capture_to(c, hwnd);
            invalidate(hwnd);
        }
        set_eax(c, 0);
        return;
    case 0x0200: { // WM_MOUSEMOVE: pressed while the pointer is over it
        auto it = buttons.find(hwnd);
        if (w && it != buttons.end() && it->second.tracking) {
            int32_t x = int16_t(arg(c, 3) & 0xffff), y = int16_t(arg(c, 3) >> 16);
            bool inside = x >= 0 && y >= 0 && x < w->w && y < w->h;
            if (inside != it->second.pushed) {
                it->second.pushed = inside;
                invalidate(hwnd);
            }
        }
        set_eax(c, 0);
        return;
    }
    case 0x0202: { // WM_LBUTTONUP
        auto it = buttons.find(hwnd);
        if (it != buttons.end() && it->second.tracking) {
            bool fire = it->second.pushed;
            it->second.pushed = it->second.tracking = false;
            set_capture_to(c, 0);
            invalidate(hwnd);
            if (fire)
                click(c, hwnd);
        }
        set_eax(c, 0);
        return;
    }
    case 0x0100: // WM_KEYDOWN: space presses
        if (wp == 0x20 && w) {
            buttons[hwnd].pushed = true;
            invalidate(hwnd);
            set_eax(c, 0);
            return;
        }
        break;
    case 0x0101: // WM_KEYUP: and releasing it clicks
        if (wp == 0x20 && buttons[hwnd].pushed) {
            buttons[hwnd].pushed = false;
            click(c, hwnd);
            set_eax(c, 0);
            return;
        }
        break;
    case 0x00f0: // BM_GETCHECK
        set_eax(c, buttons[hwnd].check);
        return;
    case 0x00f1: // BM_SETCHECK
        buttons[hwnd].check = wp;
        invalidate(hwnd);
        set_eax(c, 0);
        return;
    case 0x00f2: // BM_GETSTATE
        set_eax(c,
                buttons[hwnd].check | (buttons[hwnd].pushed ? 4 : 0) | (focused(c, hwnd) ? 8 : 0));
        return;
    case 0x00f3: // BM_SETSTATE
        buttons[hwnd].pushed = wp != 0;
        invalidate(hwnd);
        set_eax(c, 0);
        return;
    case 0x00f4: // BM_SETSTYLE: the push-button kind changes (default or not)
        if (w) {
            w->style = (w->style & ~0xffffu) | (wp & 0xffff);
            if (arg(c, 3))
                w->update_pending = true;
        }
        set_eax(c, 0);
        return;
    case 0x00f5: // BM_CLICK
        click(c, hwnd);
        set_eax(c, 0);
        return;
    }
    def_window_proc(c, w && w->unicode);
}

// ---- EDIT -----------------------------------------------------------------
// One line of text; the text itself lives in the window's caption, so
// WM_GETTEXT/WM_SETTEXT stay DefWindowProc's.
struct EditState {
    uint32_t caret = 0, anchor = 0; // byte offsets into the caption
    uint32_t limit = 30000;
    bool modified = false, read_only = false;
    uint32_t password = 0;
};
std::map<uint32_t, EditState> edits;

// Offsets move by whole UTF-8 characters.
uint32_t prev_char(const std::string &s, uint32_t at) {
    while (at && (static_cast<unsigned char>(s[--at]) & 0xc0) == 0x80) {
    }
    return at;
}
uint32_t next_char(const std::string &s, uint32_t at) {
    if (at < s.size())
        ++at;
    while (at < s.size() && (static_cast<unsigned char>(s[at]) & 0xc0) == 0x80)
        ++at;
    return at;
}
uint32_t char_count(const std::string &s, uint32_t upto) {
    return wide_units(s.substr(0, std::min<size_t>(upto, s.size())));
}
uint32_t byte_at(const std::string &s, uint32_t chars) {
    uint32_t at = 0;
    for (uint32_t i = 0; i < chars && at < s.size(); ++i)
        at = next_char(s, at);
    return at;
}
std::string shown_text(const Window *w, const EditState &e) {
    if (!e.password && !(w->style & 0x20)) // ES_PASSWORD
        return w->title_utf8;
    return std::string(wide_units(w->title_utf8), char(e.password ? e.password : '*'));
}
bool has_border(const Window *w) {
    return (w->style & 0x00800000) || (w->exstyle & 0x200); // WS_BORDER, WS_EX_CLIENTEDGE
}
void paint_edit(X86 *c, uint32_t hwnd, uint32_t into) {
    Window *w = find_window(hwnd);
    if (!w)
        return;
    const EditState e = edits[hwnd];
    const std::string shown = shown_text(w, e), real = w->title_utf8;
    const int32_t width = w->w, height = w->h;
    const bool enabled = w->enabled, border = has_border(w), ro = e.read_only || (w->style & 0x800);
    const uint32_t align = w->style & 3; // ES_LEFT / ES_CENTER / ES_RIGHT
    const bool has_focus = focused(c, hwnd);
    Canvas canvas(hwnd, into);
    if (!canvas.hdc)
        return;
    const uint32_t msg = ro || !enabled ? 0x0138 /* WM_CTLCOLORSTATIC */ : 0x0133 /* EDIT */;
    const uint32_t back =
        parent_background(c, hwnd, msg, canvas.hdc, ro || !enabled ? kFace : kWindow);
    fill_rect(canvas.hdc, 0, 0, width, height, back);
    int32_t pad = 1;
    if (border) {
        edge(canvas.hdc, width, height, kShadow, kLight, kDark, kFace);
        pad = 3;
    }
    canvas.text_color(enabled ? kText : kGrey);
    // The caret's character position, in the shown text (which may be masked).
    const uint32_t caret_chars = char_count(real, e.caret),
                   anchor_chars = char_count(real, e.anchor);
    const uint32_t lo = std::min(caret_chars, anchor_chars),
                   hi = std::max(caret_chars, anchor_chars);
    const std::string before = shown.substr(0, byte_at(shown, lo));
    const std::string selected = shown.substr(before.size(), byte_at(shown, hi) - before.size());
    const int32_t full = text(canvas.hdc, shown, 0, 0, 0x7fff, height, kSingle | kNoPrefix, true);
    const int32_t inner = width - 2 * pad;
    int32_t x0 = pad + (align == 1 ? (inner - full) / 2 : align == 2 ? inner - full : 0);
    // Keep the caret in view: scroll a long text left so the caret shows.
    const int32_t caret_x = text(canvas.hdc, shown.substr(0, byte_at(shown, caret_chars)), 0, 0,
                                 0x7fff, height, kSingle | kNoPrefix, true);
    if (x0 + caret_x > width - pad - 1)
        x0 = width - pad - 1 - caret_x;
    text(canvas.hdc, shown, x0, pad, 0x7fff, height - pad, kSingle | kNoPrefix | kVCenter);
    if (has_focus && !selected.empty()) {
        int32_t sx = x0 + text(canvas.hdc, before, 0, 0, 0x7fff, height, kSingle | kNoPrefix, true);
        int32_t sw = text(canvas.hdc, selected, 0, 0, 0x7fff, height, kSingle | kNoPrefix, true);
        fill_rect(canvas.hdc, sx, pad, sx + sw, height - pad, kHighlight);
        canvas.text_color(kHighlightText);
        text(canvas.hdc, selected, sx, pad, sx + sw, height - pad, kSingle | kNoPrefix | kVCenter);
    }
    if (has_focus && !ro)
        fill_rect(canvas.hdc, x0 + caret_x, pad + 1, x0 + caret_x + 1, height - pad - 1, kText);
}
void edit_changed(X86 *c, uint32_t hwnd) {
    edits[hwnd].modified = true;
    invalidate(hwnd);
    notify(c, hwnd, 0x400); // EN_UPDATE
    notify(c, hwnd, 0x300); // EN_CHANGE
}
// Replaces the selection with `insert` (the typed character or EM_REPLACESEL's text).
void replace_selection(X86 *c, uint32_t hwnd, const std::string &insert, bool notify_change) {
    Window *w = find_window(hwnd);
    if (!w)
        return;
    auto &e = edits[hwnd];
    std::string s = w->title_utf8;
    uint32_t lo = std::min<uint32_t>(std::min(e.caret, e.anchor), uint32_t(s.size()));
    uint32_t hi = std::min<uint32_t>(std::max(e.caret, e.anchor), uint32_t(s.size()));
    std::string add = insert;
    uint32_t room = e.limit > wide_units(s) - wide_units(s.substr(lo, hi - lo))
                        ? e.limit - (wide_units(s) - wide_units(s.substr(lo, hi - lo)))
                        : 0;
    if (wide_units(add) > room) {
        add = add.substr(0, byte_at(add, room));
        if (add.empty() && !insert.empty() && hi == lo) {
            notify(c, hwnd, 0x501); // EN_MAXTEXT
            return;
        }
    }
    s = s.substr(0, lo) + add + s.substr(hi);
    w->title_utf8 = s;
    e.caret = e.anchor = lo + uint32_t(add.size());
    if (notify_change)
        edit_changed(c, hwnd);
    else
        invalidate(hwnd);
}
std::string utf8_of(uint32_t ch) {
    std::string out;
    if (ch < 0x80)
        out += char(ch);
    else if (ch < 0x800) {
        out += char(0xc0 | ch >> 6);
        out += char(0x80 | (ch & 0x3f));
    } else {
        out += char(0xe0 | ch >> 12);
        out += char(0x80 | (ch >> 6 & 0x3f));
        out += char(0x80 | (ch & 0x3f));
    }
    return out;
}
// The character under an x position (client coordinates).
uint32_t edit_hit(X86 *c, uint32_t hwnd, int32_t x) {
    Window *w = find_window(hwnd);
    if (!w)
        return 0;
    const EditState e = edits[hwnd];
    const std::string shown = shown_text(w, e), real = w->title_utf8;
    uint32_t hdc = gdi_window_dc(hwnd), best = 0;
    if (auto *dc = gdi::dc_of(hdc))
        if (w->font)
            dc->font = w->font;
    const int32_t pad = has_border(w) ? 3 : 1;
    const uint32_t n = wide_units(shown);
    for (uint32_t i = 0; i <= n; ++i) {
        int32_t at = pad + text(hdc, shown.substr(0, byte_at(shown, i)), 0, 0, 0x7fff, 100,
                                kSingle | kNoPrefix, true);
        if (at > x + 3)
            break;
        best = i;
    }
    gdi_release_window_dc(hwnd, hdc);
    (void)c;
    return byte_at(real, best);
}
bool edit_key(X86 *c, uint32_t hwnd, uint32_t vk) {
    Window *w = find_window(hwnd);
    if (!w)
        return false;
    auto &e = edits[hwnd];
    const std::string &s = w->title_utf8;
    const bool shift = g_key_state[0x10] & 0x80;
    uint32_t to = e.caret;
    switch (vk) {
    case 0x25: // VK_LEFT
        to = prev_char(s, e.caret);
        break;
    case 0x27: // VK_RIGHT
        to = next_char(s, e.caret);
        break;
    case 0x24: // VK_HOME
        to = 0;
        break;
    case 0x23: // VK_END
        to = uint32_t(s.size());
        break;
    case 0x2e: // VK_DELETE
        if (e.read_only || (w->style & 0x800))
            return true;
        if (e.caret == e.anchor)
            e.anchor = next_char(s, e.caret);
        if (e.caret != e.anchor)
            replace_selection(c, hwnd, "", true);
        return true;
    default:
        return false;
    }
    e.caret = to;
    if (!shift)
        e.anchor = to;
    invalidate(hwnd);
    return true;
}
void edit_char(X86 *c, uint32_t hwnd, uint32_t ch) {
    Window *w = find_window(hwnd);
    if (!w)
        return;
    auto &e = edits[hwnd];
    if (e.read_only || (w->style & 0x800)) // ES_READONLY
        return;
    if (ch == 8) { // backspace
        if (e.caret == e.anchor)
            e.anchor = prev_char(w->title_utf8, e.caret);
        if (e.caret != e.anchor)
            replace_selection(c, hwnd, "", true);
        return;
    }
    if (ch == 1) { // Ctrl+A
        e.anchor = 0;
        e.caret = uint32_t(w->title_utf8.size());
        invalidate(hwnd);
        return;
    }
    if (ch < 0x20 || ch == 0x7f)
        return;
    if ((w->style & 0x2000) && (ch < '0' || ch > '9')) // ES_NUMBER
        return;
    if (w->style & 0x8) // ES_UPPERCASE
        ch = ch < 0x80 ? uint32_t(toupper(int(ch))) : ch;
    else if (w->style & 0x10) // ES_LOWERCASE
        ch = ch < 0x80 ? uint32_t(tolower(int(ch))) : ch;
    // WM_CHAR from an ANSI window carries a Latin-1 byte.
    replace_selection(c, hwnd, utf8_of(ch), true);
}
void edit_proc(X86 *c) {
    const uint32_t hwnd = arg(c, 0), msg = arg(c, 1), wp = arg(c, 2), lp = arg(c, 3);
    Window *w = find_window(hwnd);
    if (common(c, w, msg)) {
        if (msg == 0x0007 && w) { // WM_SETFOCUS selects the whole text, as a tab into it does
            auto &e = edits[hwnd];
            e.anchor = 0;
            e.caret = uint32_t(w->title_utf8.size());
            notify(c, hwnd, 0x100); // EN_SETFOCUS
        } else if (msg == 0x0008)
            notify(c, hwnd, 0x200); // EN_KILLFOCUS
        return;
    }
    switch (msg) {
    case 0x0001: // WM_CREATE
        if (w)
            edits[hwnd].caret = edits[hwnd].anchor = uint32_t(w->title_utf8.size());
        break;
    case 0x0002: // WM_DESTROY
        edits.erase(hwnd);
        break;
    case 0x000c: { // WM_SETTEXT: the caret goes to the start, nothing is modified
        def_window_proc(c, w && w->unicode);
        uint32_t result = c->r[R_EAX];
        auto &e = edits[hwnd];
        e.caret = e.anchor = 0;
        e.modified = false;
        invalidate(hwnd);
        notify(c, hwnd, 0x400);
        notify(c, hwnd, 0x300);
        set_eax(c, result);
        return;
    }
    case 0x000f: // WM_PAINT
    case 0x0318: // WM_PRINTCLIENT
        paint_edit(c, hwnd, msg == 0x000f ? 0 : wp);
        set_eax(c, 0);
        return;
    case 0x0087: // WM_GETDLGCODE: DLGC_WANTCHARS | DLGC_HASSETSEL | DLGC_WANTARROWS
        set_eax(c, 0x89);
        return;
    case 0x0100: // WM_KEYDOWN
        set_eax(c, 0);
        if (edit_key(c, hwnd, wp))
            return;
        break;
    case 0x0102: // WM_CHAR
        edit_char(c, hwnd, w && w->unicode ? wp : wp & 0xff);
        set_eax(c, 0);
        return;
    case 0x0201: // WM_LBUTTONDOWN: focus, and the caret where it was clicked
    case 0x0203: {
        guest_call(c, imports_resolve("USER32.dll", "SetFocus"), hwnd);
        auto &e = edits[hwnd];
        e.caret = e.anchor = edit_hit(c, hwnd, int16_t(lp & 0xffff));
        invalidate(hwnd);
        set_eax(c, 0);
        return;
    }
    case 0x00b0: { // EM_GETSEL
        const auto &e = edits[hwnd];
        const std::string s = w ? w->title_utf8 : std::string();
        uint32_t lo = char_count(s, std::min(e.caret, e.anchor)),
                 hi = char_count(s, std::max(e.caret, e.anchor));
        if (wp && gm_valid(wp, 4))
            wr32(wp, lo);
        if (lp && gm_valid(lp, 4))
            wr32(lp, hi);
        set_eax(c, (std::min<uint32_t>(hi, 0xffff) << 16) | std::min<uint32_t>(lo, 0xffff));
        return;
    }
    case 0x00b1: { // EM_SETSEL(start, end): -1 start clears, -1 end means the end
        auto &e = edits[hwnd];
        const std::string s = w ? w->title_utf8 : std::string();
        const uint32_t n = wide_units(s);
        int32_t a = int32_t(wp), b = int32_t(lp);
        if (a < 0) {
            e.anchor = e.caret;
        } else {
            uint32_t ua = std::min<uint32_t>(uint32_t(a), n);
            uint32_t ub = b < 0 ? n : std::min<uint32_t>(uint32_t(b), n);
            e.anchor = byte_at(s, ua);
            e.caret = byte_at(s, ub);
        }
        invalidate(hwnd);
        set_eax(c, 1);
        return;
    }
    case 0x00c2: // EM_REPLACESEL
        replace_selection(c, hwnd, w && w->unicode ? gm_wstr(lp) : cp1252_to_utf8(gm_str(lp)),
                          true);
        set_eax(c, 0);
        return;
    case 0x00c5: // EM_LIMITTEXT
        edits[hwnd].limit = wp ? wp : 0x7ffffffe;
        set_eax(c, 0);
        return;
    case 0x00d5: // EM_GETLIMITTEXT
        set_eax(c, edits[hwnd].limit);
        return;
    case 0x00b8: // EM_GETMODIFY
        set_eax(c, edits[hwnd].modified);
        return;
    case 0x00b9: // EM_SETMODIFY
        edits[hwnd].modified = wp != 0;
        set_eax(c, 0);
        return;
    case 0x00cf: // EM_SETREADONLY
        edits[hwnd].read_only = wp != 0;
        if (w)
            w->style = wp ? w->style | 0x800 : w->style & ~0x800u;
        invalidate(hwnd);
        set_eax(c, 1);
        return;
    case 0x00cc: // EM_SETPASSWORDCHAR
        edits[hwnd].password = wp;
        invalidate(hwnd);
        set_eax(c, 0);
        return;
    case 0x00d2: // EM_GETPASSWORDCHAR
        set_eax(c, edits[hwnd].password);
        return;
    case 0x00ba: // EM_GETLINECOUNT
        set_eax(c, 1);
        return;
    case 0x00bb: // EM_LINEINDEX
    case 0x00c9: // EM_LINEFROMCHAR
    case 0x00ce: // EM_GETFIRSTVISIBLELINE
    case 0x00c6: // EM_CANUNDO
    case 0x00cd: // EM_EMPTYUNDOBUFFER
    case 0x00b7: // EM_SCROLLCARET
    case 0x00d3: // EM_SETMARGINS
    case 0x00b3: // EM_SETRECT
    case 0x00b4: // EM_SETRECTNP
        set_eax(c, 0);
        return;
    case 0x00c1: // EM_LINELENGTH
        set_eax(c, w ? wide_units(w->title_utf8) : 0);
        return;
    }
    def_window_proc(c, w && w->unicode);
}

// ---- COMBOBOX -------------------------------------------------------------
// CBS_DROPDOWN keeps an EDIT child for its text, as Windows does (the VCL
// finds it with GetWindow(GW_CHILD) and subclasses it); CBS_DROPDOWNLIST
// shows the selected item itself. The list opens as a popup under the box.
struct ComboItem {
    std::string text;
    uint32_t data = 0;
};
struct ComboState {
    std::vector<ComboItem> items;
    int32_t sel = -1, hot = -1, top = 0;
    uint32_t edit = 0, list = 0;
    uint32_t item_height = 16;
};
std::map<uint32_t, ComboState> combos;
std::map<uint32_t, uint32_t> list_owner; // popup list -> combo box
uint32_t list_class_atom = 0, edit_class_atom = 0;
constexpr int32_t kArrow = 16, kVisibleItems = 8;

uint32_t combo_kind(const Window *w) {
    return w ? w->style & 3 : 0;
}
std::string item_string(uint32_t p, bool wide) {
    return p ? (wide ? gm_wstr(p) : cp1252_to_utf8(gm_str(p))) : std::string();
}
bool prefix_match(const std::string &item, const std::string &want, bool exact) {
    if (exact ? item.size() != want.size() : item.size() < want.size())
        return false;
    for (size_t i = 0; i < want.size(); ++i)
        if (tolower(static_cast<unsigned char>(item[i])) !=
            tolower(static_cast<unsigned char>(want[i])))
            return false;
    return true;
}
int32_t find_item(const ComboState &s, int32_t after, const std::string &want, bool exact) {
    const int32_t n = int32_t(s.items.size());
    for (int32_t k = 1; k <= n; ++k) {
        int32_t i = (after + k + n) % n;
        if (after < 0)
            i = k - 1;
        if (prefix_match(s.items[size_t(i)].text, want, exact))
            return i;
    }
    return -1;
}
// The edit child shows the selected item's text.
void combo_show_selection(X86 *c, uint32_t hwnd) {
    auto &s = combos[hwnd];
    const std::string text =
        s.sel >= 0 && size_t(s.sel) < s.items.size() ? s.items[size_t(s.sel)].text : "";
    if (Window *e = find_window(s.edit)) {
        e->title_utf8 = text;
        edits[s.edit].caret = 0;
        edits[s.edit].anchor = uint32_t(text.size());
        e->update_pending = true;
    } else if (Window *w = find_window(hwnd)) {
        w->title_utf8 = text;
    }
    invalidate(hwnd);
    (void)c;
}
void close_list(X86 *c, uint32_t hwnd, bool accept);
void paint_combo(X86 *c, uint32_t hwnd, uint32_t into) {
    Window *w = find_window(hwnd);
    if (!w)
        return;
    const ComboState s = combos[hwnd];
    const int32_t width = w->w, height = std::min<int32_t>(w->h, int32_t(s.item_height) + 6);
    const bool enabled = w->enabled, list_only = combo_kind(w) == 3, has_focus = focused(c, hwnd);
    const std::string shown =
        s.sel >= 0 && size_t(s.sel) < s.items.size() ? s.items[size_t(s.sel)].text : w->title_utf8;
    Canvas canvas(hwnd, into);
    if (!canvas.hdc)
        return;
    const uint32_t back = parent_background(c, hwnd, 0x0133, canvas.hdc, enabled ? kWindow : kFace);
    fill_rect(canvas.hdc, 0, 0, width, height, back);
    edge(canvas.hdc, width, height, kShadow, kLight, kDark, kFace);
    if (list_only) {
        canvas.text_color(enabled ? (has_focus ? kHighlightText : kText) : kGrey);
        if (has_focus)
            fill_rect(canvas.hdc, 3, 3, width - kArrow - 3, height - 3, kHighlight);
        text(canvas.hdc, shown, 4, 2, width - kArrow - 3, height - 2,
             kSingle | kNoPrefix | kVCenter);
    }
    // The arrow button.
    const int32_t ax = width - kArrow - 2, ay = 2, ab = height - 2, ar = width - 2;
    fill_rect(canvas.hdc, ax, ay, ar, ab, kFace);
    fill_rect(canvas.hdc, ax, ay, ar, ay + 1, kLight);
    fill_rect(canvas.hdc, ax, ay, ax + 1, ab, kLight);
    fill_rect(canvas.hdc, ax, ab - 1, ar, ab, kDark);
    fill_rect(canvas.hdc, ar - 1, ay, ar, ab, kDark);
    const int32_t cx = ax + kArrow / 2, cy = (ay + ab) / 2 - 1;
    for (int32_t i = 0; i < 4; ++i)
        fill_rect(canvas.hdc, cx - 3 + i, cy + i, cx + 4 - i, cy + i + 1, enabled ? kText : kGrey);
}
void open_list(X86 *c, uint32_t hwnd) {
    Window *w = find_window(hwnd);
    auto &s = combos[hwnd];
    if (!w || s.list || !list_class_atom)
        return;
    notify(c, hwnd, 7); // CBN_DROPDOWN
    w = find_window(hwnd);
    if (!w)
        return;
    int32_t x, y;
    client_origin(hwnd, &x, &y);
    const int32_t rows =
        std::max<int32_t>(1, std::min<int32_t>(kVisibleItems, int32_t(s.items.size())));
    const int32_t top = y + std::min<int32_t>(w->h, int32_t(s.item_height) + 6);
    uint32_t args[12] = {0x8 /* WS_EX_TOPMOST */,
                         list_class_atom,
                         0,
                         0x80800000 /* WS_POPUP|WS_BORDER */,
                         uint32_t(x),
                         uint32_t(top),
                         uint32_t(w->w),
                         uint32_t(rows * int32_t(s.item_height) + 2),
                         hwnd,
                         0,
                         0,
                         0};
    uint32_t list = guest_call(c, imports_resolve("USER32.dll", "CreateWindowExA"), args, 12);
    if (!list)
        return;
    s = combos[hwnd];
    combos[hwnd].list = list;
    combos[hwnd].hot = combos[hwnd].sel;
    combos[hwnd].top = std::max(0, std::min(combos[hwnd].sel, int32_t(s.items.size()) - rows));
    list_owner[list] = hwnd;
    if (Window *l = find_window(list)) {
        l->visible = true;
        l->style |= 0x10000000; // WS_VISIBLE
        l->update_pending = true;
        reorder_window(list, 0);
    }
    set_capture_to(c, list);
}
void close_list(X86 *c, uint32_t hwnd, bool accept) {
    auto it = combos.find(hwnd);
    if (it == combos.end() || !it->second.list)
        return;
    uint32_t list = it->second.list;
    int32_t hot = it->second.hot;
    it->second.list = 0;
    list_owner.erase(list);
    set_capture_to(c, 0);
    destroy_window(c, list);
    it = combos.find(hwnd);
    if (it == combos.end())
        return;
    if (accept && hot >= 0 && hot != it->second.sel) {
        it->second.sel = hot;
        combo_show_selection(c, hwnd);
        notify(c, hwnd, 9); // CBN_SELENDOK
        notify(c, hwnd, 1); // CBN_SELCHANGE
    }
    notify(c, hwnd, 8); // CBN_CLOSEUP
    invalidate(hwnd);
}
void select_by_key(X86 *c, uint32_t hwnd, int32_t delta) {
    auto &s = combos[hwnd];
    if (s.items.empty())
        return;
    int32_t next =
        s.sel < 0 ? 0 : std::max(0, std::min(int32_t(s.items.size()) - 1, s.sel + delta));
    if (next == s.sel)
        return;
    s.sel = next;
    combo_show_selection(c, hwnd);
    notify(c, hwnd, 1); // CBN_SELCHANGE
}
void list_proc(X86 *c) {
    const uint32_t hwnd = arg(c, 0), msg = arg(c, 1), lp = arg(c, 3);
    Window *w = find_window(hwnd);
    auto owner = list_owner.find(hwnd);
    const uint32_t combo = owner == list_owner.end() ? 0 : owner->second;
    switch (msg) {
    case 0x000f: { // WM_PAINT
        if (!w || !combo) {
            def_window_proc(c, false);
            return;
        }
        const ComboState s = combos[combo];
        const uint32_t font = find_window(combo) ? find_window(combo)->font : 0;
        w->font = font;
        const int32_t width = w->w, height = w->h;
        Canvas canvas(hwnd, 0);
        if (!canvas.hdc)
            return;
        fill_rect(canvas.hdc, 0, 0, width, height, kWindow);
        fill_rect(canvas.hdc, 0, 0, width, 1, kDark);
        fill_rect(canvas.hdc, 0, 0, 1, height, kDark);
        fill_rect(canvas.hdc, 0, height - 1, width, height, kDark);
        fill_rect(canvas.hdc, width - 1, 0, width, height, kDark);
        for (int32_t i = s.top, row = 0; i < int32_t(s.items.size()) && row < kVisibleItems;
             ++i, ++row) {
            const int32_t t = 1 + row * int32_t(s.item_height), b = t + int32_t(s.item_height);
            const bool hot = i == s.hot;
            if (hot)
                fill_rect(canvas.hdc, 1, t, width - 1, b, kHighlight);
            canvas.text_color(hot ? kHighlightText : kText);
            text(canvas.hdc, s.items[size_t(i)].text, 3, t, width - 2, b,
                 kSingle | kNoPrefix | kVCenter);
        }
        set_eax(c, 0);
        return;
    }
    case 0x0200:   // WM_MOUSEMOVE: the item under the pointer lights up
    case 0x0201:   // WM_LBUTTONDOWN
    case 0x0202: { // WM_LBUTTONUP
        if (!w || !combo) {
            set_eax(c, 0);
            return;
        }
        const int32_t x = int16_t(lp & 0xffff), y = int16_t(lp >> 16);
        const bool inside = x >= 0 && y >= 0 && x < w->w && y < w->h;
        auto &s = combos[combo];
        if (inside) {
            int32_t i = s.top + (y - 1) / int32_t(s.item_height);
            if (i >= 0 && i < int32_t(s.items.size()) && i != s.hot) {
                s.hot = i;
                w->update_pending = true;
            }
        }
        if (msg == 0x0202 && inside)
            close_list(c, combo, true);
        else if (msg == 0x0201 && !inside) // a click elsewhere closes it unchanged
            close_list(c, combo, false);
        set_eax(c, 0);
        return;
    }
    case 0x0002: // WM_DESTROY
        list_owner.erase(hwnd);
        break;
    }
    def_window_proc(c, false);
}
void combo_proc(X86 *c) {
    const uint32_t hwnd = arg(c, 0), msg = arg(c, 1), wp = arg(c, 2), lp = arg(c, 3);
    Window *w = find_window(hwnd);
    const bool wide = w && w->unicode;
    if (msg == 0x0030 || msg == 0x0031 || msg == 0x0014 || msg == 0x000a) { // fonts, erase, enable
        if (msg == 0x0030)
            if (Window *e = find_window(combos[hwnd].edit)) {
                e->font = wp;
                e->update_pending = true;
            }
        common(c, w, msg);
        return;
    }
    switch (msg) {
    case 0x0001: { // WM_CREATE: the edit child of a drop-down combo box
        auto &s = combos[hwnd];
        if (w && combo_kind(w) != 3) {
            const int32_t h = std::min<int32_t>(w->h, int32_t(s.item_height) + 6);
            uint32_t args[12] = {0,
                                 edit_class_atom,
                                 0,
                                 0x50000080 /* WS_CHILD|WS_VISIBLE|ES_AUTOHSCROLL */,
                                 3,
                                 3,
                                 uint32_t(std::max(1, w->w - kArrow - 6)),
                                 uint32_t(std::max(1, h - 6)),
                                 hwnd,
                                 1001,
                                 0,
                                 0};
            s.edit = guest_call(c, imports_resolve("USER32.dll", "CreateWindowExA"), args, 12);
        }
        set_eax(c, 0);
        return;
    }
    case 0x0002: // WM_DESTROY
        close_list(c, hwnd, false);
        combos.erase(hwnd);
        break;
    case 0x0007: // WM_SETFOCUS: a drop-down combo box hands the keyboard to its edit
        if (Window *e = find_window(combos[hwnd].edit)) {
            (void)e;
            guest_call(c, imports_resolve("USER32.dll", "SetFocus"), combos[hwnd].edit);
        } else
            invalidate(hwnd);
        notify(c, hwnd, 3); // CBN_SETFOCUS
        set_eax(c, 0);
        return;
    case 0x0008: // WM_KILLFOCUS
        invalidate(hwnd);
        notify(c, hwnd, 4); // CBN_KILLFOCUS
        set_eax(c, 0);
        return;
    case 0x000c: // WM_SETTEXT: the edit's text
    case 0x000d: // WM_GETTEXT
    case 0x000e: // WM_GETTEXTLENGTH
        if (combos[hwnd].edit && find_window(combos[hwnd].edit)) {
            set_eax(c, host_dispatch_to_wndproc(c, combos[hwnd].edit, msg, wp, lp));
            return;
        }
        if (msg == 0x000c && w) { // a list-only box shows the matching item
            const std::string want = item_string(lp, wide);
            auto &s = combos[hwnd];
            s.sel = find_item(s, -1, want, true);
            invalidate(hwnd);
        }
        if (msg != 0x000c) {
            auto &s = combos[hwnd];
            if (combo_kind(w) == 3 && w) {
                w->title_utf8 =
                    s.sel >= 0 && size_t(s.sel) < s.items.size() ? s.items[size_t(s.sel)].text : "";
            }
        }
        break;
    case 0x000f: // WM_PAINT
    case 0x0318: // WM_PRINTCLIENT
        paint_combo(c, hwnd, msg == 0x000f ? 0 : wp);
        set_eax(c, 0);
        return;
    case 0x0087: // WM_GETDLGCODE: DLGC_WANTCHARS | DLGC_WANTARROWS
        set_eax(c, 0x81);
        return;
    case 0x0201: // WM_LBUTTONDOWN: the arrow (or a list-only box anywhere) opens the list
    case 0x0203:
        if (w) {
            const int32_t x = int16_t(lp & 0xffff);
            guest_call(c, imports_resolve("USER32.dll", "SetFocus"), hwnd);
            if (combos[hwnd].list)
                close_list(c, hwnd, false);
            else if (combo_kind(w) == 3 || x >= w->w - kArrow - 2)
                open_list(c, hwnd);
        }
        set_eax(c, 0);
        return;
    case 0x0100: // WM_KEYDOWN: arrows move the selection, F4 opens the list
        if (wp == 0x26 || wp == 0x28) {
            if (combos[hwnd].list) {
                auto &s = combos[hwnd];
                s.hot = std::max(
                    0, std::min(int32_t(s.items.size()) - 1, s.hot + (wp == 0x28 ? 1 : -1)));
                if (Window *l = find_window(s.list))
                    l->update_pending = true;
            } else
                select_by_key(c, hwnd, wp == 0x28 ? 1 : -1);
            set_eax(c, 0);
            return;
        }
        if (wp == 0x73) { // VK_F4
            if (combos[hwnd].list)
                close_list(c, hwnd, true);
            else
                open_list(c, hwnd);
            set_eax(c, 0);
            return;
        }
        if ((wp == 0x0d || wp == 0x1b) && combos[hwnd].list) {
            close_list(c, hwnd, wp == 0x0d);
            set_eax(c, 0);
            return;
        }
        break;
    case 0x0102: // WM_CHAR in a list-only box: jump to the next item starting with it
        if (w && combo_kind(w) == 3 && wp >= 0x20) {
            auto &s = combos[hwnd];
            int32_t i = find_item(s, s.sel, std::string(1, char(wp)), false);
            if (i >= 0 && i != s.sel) {
                s.sel = i;
                combo_show_selection(c, hwnd);
                notify(c, hwnd, 1);
            }
        }
        set_eax(c, 0);
        return;
    case 0x0143:   // CB_ADDSTRING
    case 0x014a: { // CB_INSERTSTRING
        auto &s = combos[hwnd];
        ComboItem item{item_string(lp, wide), 0};
        int32_t at = msg == 0x0143 || int32_t(wp) < 0 || size_t(wp) > s.items.size()
                         ? int32_t(s.items.size())
                         : int32_t(wp);
        if (msg == 0x0143 && w && (w->style & 0x100)) // CBS_SORT
            at = int32_t(std::upper_bound(s.items.begin(), s.items.end(), item,
                                          [](const ComboItem &a, const ComboItem &b) {
                                              return a.text < b.text;
                                          }) -
                         s.items.begin());
        s.items.insert(s.items.begin() + at, item);
        if (s.sel >= at)
            ++s.sel;
        set_eax(c, uint32_t(at));
        return;
    }
    case 0x0144: { // CB_DELETESTRING
        auto &s = combos[hwnd];
        if (wp >= s.items.size()) {
            set_eax(c, 0xffffffff);
            return;
        }
        s.items.erase(s.items.begin() + wp);
        if (s.sel == int32_t(wp))
            s.sel = -1;
        else if (s.sel > int32_t(wp))
            --s.sel;
        invalidate(hwnd);
        set_eax(c, uint32_t(s.items.size()));
        return;
    }
    case 0x0146: // CB_GETCOUNT
        set_eax(c, uint32_t(combos[hwnd].items.size()));
        return;
    case 0x0147: // CB_GETCURSEL
        set_eax(c, uint32_t(combos[hwnd].sel));
        return;
    case 0x0148:   // CB_GETLBTEXT
    case 0x0149: { // CB_GETLBTEXTLEN
        auto &s = combos[hwnd];
        if (wp >= s.items.size()) {
            set_eax(c, 0xffffffff);
            return;
        }
        const std::string &t = s.items[wp].text;
        if (msg == 0x0149)
            set_eax(c, wide ? wide_units(t) : uint32_t(t.size()));
        else
            set_eax(c, put_text(lp, (wide ? wide_units(t) : uint32_t(t.size())) + 1, t, wide));
        return;
    }
    case 0x014b: // CB_RESETCONTENT
        combos[hwnd].items.clear();
        combos[hwnd].sel = -1;
        invalidate(hwnd);
        set_eax(c, 0);
        return;
    case 0x014c:   // CB_FINDSTRING
    case 0x0158:   // CB_FINDSTRINGEXACT
    case 0x014d: { // CB_SELECTSTRING
        auto &s = combos[hwnd];
        int32_t i = find_item(s, int32_t(wp), item_string(lp, wide), msg == 0x0158);
        if (msg == 0x014d && i >= 0) {
            s.sel = i;
            combo_show_selection(c, hwnd);
        }
        set_eax(c, uint32_t(i));
        return;
    }
    case 0x014e: { // CB_SETCURSEL
        auto &s = combos[hwnd];
        s.sel = int32_t(wp) < int32_t(s.items.size()) ? int32_t(wp) : -1;
        combo_show_selection(c, hwnd);
        set_eax(c, uint32_t(s.sel));
        return;
    }
    case 0x014f: // CB_SHOWDROPDOWN
        if (wp)
            open_list(c, hwnd);
        else
            close_list(c, hwnd, false);
        set_eax(c, 1);
        return;
    case 0x0150: { // CB_GETITEMDATA
        auto &s = combos[hwnd];
        set_eax(c, wp < s.items.size() ? s.items[wp].data : 0xffffffff);
        return;
    }
    case 0x0151: { // CB_SETITEMDATA
        auto &s = combos[hwnd];
        if (wp < s.items.size())
            s.items[wp].data = lp;
        set_eax(c, wp < s.items.size() ? 1 : 0xffffffff);
        return;
    }
    case 0x0153: // CB_SETITEMHEIGHT
        if (int32_t(wp) >= 0 && lp > 0 && lp < 256)
            combos[hwnd].item_height = lp;
        set_eax(c, 0);
        return;
    case 0x0154: // CB_GETITEMHEIGHT
        set_eax(c, combos[hwnd].item_height);
        return;
    case 0x0157: // CB_GETDROPPEDSTATE
        set_eax(c, combos[hwnd].list != 0);
        return;
    case 0x0152: { // CB_GETDROPPEDCONTROLRECT: the box and its list, in screen coordinates
        int32_t x = 0, y = 0;
        client_origin(hwnd, &x, &y);
        if (w && lp && gm_valid(lp, 16)) {
            wr32(lp, uint32_t(x));
            wr32(lp + 4, uint32_t(y));
            wr32(lp + 8, uint32_t(x + w->w));
            wr32(lp + 12, uint32_t(y + w->h + kVisibleItems * int32_t(combos[hwnd].item_height)));
        }
        set_eax(c, 1);
        return;
    }
    case 0x0140: // CB_GETEDITSEL
    case 0x0142: // CB_SETEDITSEL
    case 0x0141: // CB_LIMITTEXT
        if (uint32_t e = combos[hwnd].edit) {
            uint32_t em = msg == 0x0140 ? 0xb0 : msg == 0x0141 ? 0xc5 : 0xb1;
            uint32_t a = msg == 0x0142 ? uint32_t(int16_t(lp & 0xffff)) : wp;
            uint32_t b = msg == 0x0142 ? uint32_t(int16_t(lp >> 16)) : lp;
            set_eax(c, host_dispatch_to_wndproc(c, e, em, a, b));
            return;
        }
        set_eax(c, msg == 0x0140 ? 0 : 1);
        return;
    case 0x0155: // CB_SETEXTENDEDUI
    case 0x0156: // CB_GETEXTENDEDUI
    case 0x0160: // CB_SETDROPPEDWIDTH
    case 0x015b: // CB_GETTOPINDEX
    case 0x015c: // CB_SETTOPINDEX
        set_eax(c, 0);
        return;
    case 0x0111: // WM_COMMAND from the edit child: its changes are the box's
        if (lp == combos[hwnd].edit) {
            uint32_t code = wp >> 16;
            if (code == 0x300) {
                combos[hwnd].sel = -1;
                notify(c, hwnd, 5); // CBN_EDITCHANGE
            } else if (code == 0x400)
                notify(c, hwnd, 6); // CBN_EDITUPDATE
            set_eax(c, 0);
            return;
        }
        break;
    }
    def_window_proc(c, wide);
}

// ---- msctls_statusbar32 ---------------------------------------------------
// The common control MFC's CStatusBar is: a row of sunken parts along the
// bottom of the frame, each with a text. SB_SETPARTS gives their right edges
// (-1 for "to the end"); MFC sizes and places the bar itself.
struct StatusBar {
    std::vector<int32_t> edges{-1};
    std::vector<std::string> texts{""};
    std::vector<uint32_t> flags{0};
    bool simple = false;
    std::string simple_text;
};
std::map<uint32_t, StatusBar> status_bars;
constexpr int32_t kStatusBorder = 2, kStatusGap = 2;

// The rectangle of part `i` in client coordinates.
bool status_part(const Window *w, const StatusBar &sb, uint32_t i, int32_t r[4]) {
    if (!w || i >= sb.edges.size())
        return false;
    int32_t left = i ? sb.edges[i - 1] + kStatusGap : 0, right = sb.edges[i];
    if (right < 0 || right > w->w)
        right = w->w;
    r[0] = left;
    r[1] = kStatusBorder;
    r[2] = std::max(left, right);
    r[3] = std::max(kStatusBorder, int32_t(w->h));
    return true;
}
void paint_status_bar(uint32_t hwnd, uint32_t into) {
    Window *w = find_window(hwnd);
    auto it = status_bars.find(hwnd);
    if (!w || it == status_bars.end())
        return;
    Canvas cv(hwnd, into);
    if (!cv.hdc)
        return;
    const StatusBar &sb = it->second;
    fill_rect(cv.hdc, 0, 0, w->w, w->h, kFace);
    cv.text_color(kText);
    auto part = [&](int32_t r[4], const std::string &text, uint32_t flags) {
        if (!(flags & 0x100)) { // SBT_NOBORDERS
            bool popout = flags & 0x200;
            fill_rect(cv.hdc, r[0], r[1], r[2], r[1] + 1, popout ? kLight : kShadow);
            fill_rect(cv.hdc, r[0], r[1], r[0] + 1, r[3], popout ? kLight : kShadow);
            fill_rect(cv.hdc, r[0], r[3] - 1, r[2], r[3], popout ? kShadow : kLight);
            fill_rect(cv.hdc, r[2] - 1, r[1], r[2], r[3], popout ? kShadow : kLight);
        }
        // A tab splits the text: left | centred | right.
        std::string cols[3];
        size_t n = 0;
        for (char ch : text)
            if (ch == '\t' && n < 2)
                ++n;
            else
                cols[n] += ch;
        const uint32_t align[3] = {0, kCenter, kRight};
        for (size_t k = 0; k <= n; ++k)
            if (!cols[k].empty())
                user32::text(cv.hdc, cols[k], r[0] + 3, r[1] + 1, r[2] - 3, r[3] - 1,
                             align[k] | kVCenter | kSingle | kNoPrefix);
    };
    if (sb.simple) {
        int32_t r[4] = {0, kStatusBorder, int32_t(w->w), int32_t(w->h)};
        part(r, sb.simple_text, 0);
        return;
    }
    for (uint32_t i = 0; i < sb.edges.size(); ++i) {
        int32_t r[4];
        if (status_part(w, sb, i, r))
            part(r, sb.texts[i], sb.flags[i]);
    }
}
void status_bar_proc(X86 *c) {
    const uint32_t hwnd = arg(c, 0), msg = arg(c, 1), wp = arg(c, 2), lp = arg(c, 3);
    Window *w = find_window(hwnd);
    if (common(c, w, msg))
        return;
    StatusBar &sb = status_bars[hwnd];
    switch (msg) {
    case 0x0002: // WM_DESTROY
        status_bars.erase(hwnd);
        break;
    case 0x000c: // WM_SETTEXT: part 0's text
        sb.texts[0] = cp1252_to_utf8(gm_str(lp, 1024));
        def_window_proc(c, false);
        invalidate(hwnd);
        set_eax(c, 1);
        return;
    case 0x000f: // WM_PAINT
    case 0x0318: // WM_PRINTCLIENT
        paint_status_bar(hwnd, msg == 0x000f ? 0 : wp);
        set_eax(c, 0);
        return;
    case 0x0401: { // SB_SETTEXTA (part | flags, text)
        uint32_t i = wp & 0xff;
        std::string text = lp > 0xffff ? cp1252_to_utf8(gm_str(lp, 1024)) : "";
        if (i == 0xff) {
            sb.simple_text = text;
        } else if (i < sb.edges.size()) {
            sb.texts[i] = text;
            sb.flags[i] = wp & 0xff00;
        } else {
            set_eax(c, 0);
            return;
        }
        invalidate(hwnd);
        set_eax(c, 1);
        return;
    }
    case 0x0402:   // SB_GETTEXTA (part, buffer): length | flags << 16
    case 0x0403: { // SB_GETTEXTLENGTHA (part)
        uint32_t i = wp & 0xff;
        if (i >= sb.edges.size()) {
            set_eax(c, 0);
            return;
        }
        std::string text = utf8_to_cp1252(sb.texts[i]);
        if (msg == 0x0402 && lp && gm_valid(lp, uint32_t(text.size()) + 1))
            memcpy(g_mem + lp, text.c_str(), text.size() + 1);
        set_eax(c, uint32_t(text.size()) | sb.flags[i] << 16);
        return;
    }
    case 0x0404: { // SB_SETPARTS (count, right edges)
        if (!wp || wp > 256 || !lp || !gm_valid(lp, wp * 4)) {
            set_eax(c, 0);
            return;
        }
        sb.edges.resize(wp);
        sb.texts.resize(wp);
        sb.flags.resize(wp);
        for (uint32_t i = 0; i < wp; ++i)
            sb.edges[i] = int32_t(rd32(lp + 4 * i));
        invalidate(hwnd);
        set_eax(c, 1);
        return;
    }
    case 0x0406: { // SB_GETPARTS (count, edges): the number of parts
        uint32_t n = std::min<uint32_t>(wp, uint32_t(sb.edges.size()));
        if (lp && gm_valid(lp, n * 4))
            for (uint32_t i = 0; i < n; ++i)
                wr32(lp + 4 * i, uint32_t(sb.edges[i]));
        set_eax(c, uint32_t(sb.edges.size()));
        return;
    }
    case 0x0407: // SB_GETBORDERS: horizontal, vertical, between parts
        if (lp && gm_valid(lp, 12)) {
            wr32(lp, 0);
            wr32(lp + 4, kStatusBorder);
            wr32(lp + 8, kStatusGap);
        }
        set_eax(c, 1);
        return;
    case 0x0408: // SB_SETMINHEIGHT
        set_eax(c, 0);
        return;
    case 0x0409: // SB_SIMPLE
        sb.simple = wp != 0;
        invalidate(hwnd);
        set_eax(c, 0);
        return;
    case 0x040a: { // SB_GETRECT (part, rect)
        int32_t r[4];
        bool ok = status_part(w, sb, wp, r) && lp && gm_valid(lp, 16);
        if (ok)
            for (int k = 0; k < 4; ++k)
                wr32(lp + 4 * k, uint32_t(r[k]));
        set_eax(c, ok);
        return;
    }
    case 0x040e: // SB_ISSIMPLE
        set_eax(c, sb.simple);
        return;
    }
    def_window_proc(c, w && w->unicode);
}

// ---- ToolbarWindow32 ------------------------------------------------------
// The common control MFC's CToolBar is: a row of picture buttons cut from one
// bitmap strip, separators between groups, and a click sends the parent
// WM_COMMAND with the button's command. MFC keeps the states up to date with
// TB_SETSTATE and places the bar itself.
struct ToolButton {
    int32_t image = 0;
    uint32_t command = 0, data = 0, text = 0;
    uint8_t state = 4, style = 0; // TBSTATE_ENABLED
};
struct Toolbar {
    std::vector<ToolButton> buttons;
    std::vector<std::pair<uint32_t, int32_t>> bitmaps; // HBITMAP, images in it
    int32_t image_w = 16, image_h = 15, button_w = 23, button_h = 22, indent = 0;
    uint32_t owner = 0;
    int armed = -1;   // the button the press began on, while the mouse is held
    int pressed = -1; // drawn down: the armed button while the pointer is on it
};
std::map<uint32_t, Toolbar> toolbars;
constexpr uint8_t kTbEnabled = 4, kTbChecked = 1, kTbPressed = 2, kTbHidden = 8,
                  kTbIndeterminate = 0x10;
constexpr uint8_t kTbSeparator = 1, kTbCheck = 2;

int32_t separator_width(const ToolButton &b) {
    return b.image > 0 ? b.image : 8;
}
// Each button's rectangle, left to right, hidden ones empty.
bool tool_rect(const Toolbar &tb, size_t index, int32_t r[4]) {
    int32_t x = tb.indent;
    for (size_t i = 0; i < tb.buttons.size(); ++i) {
        const ToolButton &b = tb.buttons[i];
        int32_t width = b.state & kTbHidden      ? 0
                        : b.style & kTbSeparator ? separator_width(b)
                                                 : tb.button_w;
        if (i == index) {
            r[0] = x;
            r[1] = 0;
            r[2] = x + width;
            r[3] = tb.button_h;
            return true;
        }
        x += width;
    }
    return false;
}
int tool_at(const Toolbar &tb, int32_t x, int32_t y) {
    for (size_t i = 0; i < tb.buttons.size(); ++i) {
        int32_t r[4];
        if (tool_rect(tb, i, r) && x >= r[0] && x < r[2] && y >= r[1] && y < r[3] &&
            !(tb.buttons[i].style & kTbSeparator))
            return int(i);
    }
    return -1;
}
int tool_by_command(const Toolbar &tb, uint32_t command) {
    for (size_t i = 0; i < tb.buttons.size(); ++i)
        if (tb.buttons[i].command == command)
            return int(i);
    return -1;
}
// Copies image `index` of the strips to (x, y): greyed (its dark pixels in
// the shadow colour, the rest left as the face) when the button is disabled.
void draw_tool_image(const Toolbar &tb, uint32_t hdc, int32_t index, int32_t x, int32_t y,
                     bool disabled) {
    uint32_t bitmap = 0;
    for (const auto &strip : tb.bitmaps) {
        if (index < strip.second) {
            bitmap = strip.first;
            break;
        }
        index -= strip.second;
    }
    if (!bitmap || index < 0)
        return;
    uint32_t src = gdi_new_dc();
    auto *dc = gdi::dc_of(src);
    if (!dc)
        return;
    dc->bitmap = bitmap;
    const uint32_t face = pixel_of(kFace) & 0xffffff;
    for (int32_t j = 0; j < tb.image_h; ++j)
        for (int32_t i = 0; i < tb.image_w; ++i) {
            uint32_t p;
            if (!gdi::read_pixel(src, int64_t(index) * tb.image_w + i, j, &p))
                continue;
            p &= 0xffffff;
            if (disabled) {
                if (p == face)
                    continue;
                uint32_t lum = ((p >> 16 & 0xff) + (p >> 8 & 0xff) + (p & 0xff)) / 3;
                if (lum > 0xc0)
                    continue;
                p = pixel_of(kShadow) & 0xffffff;
            }
            gdi::write_pixel(hdc, x + i, y + j, 0xff000000u | p);
        }
    gdi::dcs().erase(src);
}
void paint_toolbar(uint32_t hwnd, uint32_t into) {
    Window *w = find_window(hwnd);
    auto it = toolbars.find(hwnd);
    if (!w || it == toolbars.end())
        return;
    Canvas cv(hwnd, into);
    if (!cv.hdc)
        return;
    const Toolbar &tb = it->second;
    fill_rect(cv.hdc, 0, 0, w->w, w->h, kFace);
    for (size_t i = 0; i < tb.buttons.size(); ++i) {
        const ToolButton &b = tb.buttons[i];
        int32_t r[4];
        if (b.state & kTbHidden || !tool_rect(tb, i, r))
            continue;
        if (b.style & kTbSeparator)
            continue;
        const bool down = (b.state & (kTbPressed | kTbChecked)) || int(i) == tb.pressed;
        const int32_t bw = r[2] - r[0], bh = r[3] - r[1];
        // Raised: light top-left, dark bottom-right; pressed or checked: the reverse.
        fill_rect(cv.hdc, r[0], r[1], r[2], r[1] + 1, down ? kDark : kLight);
        fill_rect(cv.hdc, r[0], r[1], r[0] + 1, r[3], down ? kDark : kLight);
        fill_rect(cv.hdc, r[0], r[3] - 1, r[2], r[3], down ? kLight : kDark);
        fill_rect(cv.hdc, r[2] - 1, r[1], r[2], r[3], down ? kLight : kDark);
        fill_rect(cv.hdc, r[0] + 1, r[3] - 2, r[2] - 1, r[3] - 1, down ? kFace : kShadow);
        fill_rect(cv.hdc, r[2] - 2, r[1] + 1, r[2] - 1, r[3] - 1, down ? kFace : kShadow);
        if ((b.state & kTbChecked) && int(i) != tb.pressed)
            for (int32_t y = r[1] + 2; y < r[3] - 2; ++y) // the checked dither
                for (int32_t x = r[0] + 2 + (y & 1); x < r[2] - 2; x += 2)
                    gdi::write_pixel(cv.hdc, x, y, pixel_of(kLight));
        const int32_t shift = down ? 1 : 0;
        draw_tool_image(tb, cv.hdc, b.image, r[0] + (bw - tb.image_w) / 2 + shift,
                        r[1] + (bh - tb.image_h) / 2 + shift, !(b.state & kTbEnabled));
    }
}
// TBBUTTON: iBitmap, idCommand, fsState, fsStyle, two bytes, dwData, iString.
ToolButton read_tool_button(uint32_t p) {
    ToolButton b;
    b.image = int32_t(rd32(p));
    b.command = rd32(p + 4);
    b.state = rd8(p + 8);
    b.style = rd8(p + 9);
    b.data = rd32(p + 12);
    b.text = rd32(p + 16);
    return b;
}
// TB_ADDBITMAP's TBADDBITMAP: no instance means nID is a bitmap handle; an
// instance names a bitmap resource; the system's own strips are not drawn.
uint32_t tool_bitmap(X86 *c, uint32_t instance, uint32_t id) {
    if (!instance)
        return id;
    if (instance == 0xffffffffu)
        return 0;
    return guest_call(c, imports_resolve("USER32.dll", "LoadBitmapA"), instance, id);
}
void toolbar_proc(X86 *c) {
    const uint32_t hwnd = arg(c, 0), msg = arg(c, 1), wp = arg(c, 2), lp = arg(c, 3);
    Window *w = find_window(hwnd);
    if (common(c, w, msg))
        return;
    Toolbar &tb = toolbars[hwnd];
    auto changed = [&](bool result) {
        invalidate(hwnd);
        set_eax(c, result);
    };
    // The state bit a TB_ENABLEBUTTON-style message sets (TRUE) or clears.
    auto set_bit = [&](uint8_t bit, bool on) {
        int i = tool_by_command(tb, wp);
        if (i < 0)
            return changed(false);
        auto &state = tb.buttons[size_t(i)].state;
        state = on ? state | bit : state & ~bit;
        changed(true);
    };
    auto get_bit = [&](uint8_t bit) {
        int i = tool_by_command(tb, wp);
        set_eax(c, i < 0 ? 0xffffffffu : (tb.buttons[size_t(i)].state & bit) != 0);
    };
    switch (msg) {
    case 0x0001: // WM_CREATE
        if (w)
            tb.owner = w->parent;
        break;
    case 0x0002: // WM_DESTROY
        toolbars.erase(hwnd);
        break;
    case 0x000f: // WM_PAINT
    case 0x0318: // WM_PRINTCLIENT
        paint_toolbar(hwnd, msg == 0x000f ? 0 : wp);
        set_eax(c, 0);
        return;
    case 0x0201:   // WM_LBUTTONDOWN
    case 0x0203: { // WM_LBUTTONDBLCLK
        int i = tool_at(tb, int16_t(lp & 0xffff), int16_t(lp >> 16));
        if (i >= 0 && (tb.buttons[size_t(i)].state & kTbEnabled)) {
            tb.armed = tb.pressed = i;
            set_capture_to(c, hwnd);
            invalidate(hwnd);
        }
        set_eax(c, 0);
        return;
    }
    case 0x0200: // WM_MOUSEMOVE: pressed while the pointer stays on it
        if (tb.armed >= 0) {
            int over = tool_at(tb, int16_t(lp & 0xffff), int16_t(lp >> 16));
            int now = over == tb.armed ? over : -1;
            if (now != tb.pressed) {
                tb.pressed = now;
                invalidate(hwnd);
            }
        }
        set_eax(c, 0);
        return;
    case 0x0202: { // WM_LBUTTONUP: a click on the button pressed
        if (tb.armed < 0) {
            set_eax(c, 0);
            return;
        }
        int i = tool_at(tb, int16_t(lp & 0xffff), int16_t(lp >> 16));
        bool fire = i >= 0 && i == tb.armed;
        tb.armed = tb.pressed = -1;
        set_capture_to(c, 0);
        invalidate(hwnd);
        if (fire) {
            ToolButton &b = tb.buttons[size_t(i)];
            if (b.style & kTbCheck)
                b.state ^= kTbChecked;
            uint32_t to = tb.owner ? tb.owner : w ? w->parent : 0;
            if (to)
                host_dispatch_to_wndproc(c, to, 0x0111 /* WM_COMMAND */, b.command & 0xffff, hwnd);
        }
        set_eax(c, 0);
        return;
    }
    case 0x0401: // TB_ENABLEBUTTON
        return set_bit(kTbEnabled, lp & 0xffff);
    case 0x0402: // TB_CHECKBUTTON
        return set_bit(kTbChecked, lp & 0xffff);
    case 0x0403: // TB_PRESSBUTTON
        return set_bit(kTbPressed, lp & 0xffff);
    case 0x0404: // TB_HIDEBUTTON
        return set_bit(kTbHidden, lp & 0xffff);
    case 0x0405: // TB_INDETERMINATE
        return set_bit(kTbIndeterminate, lp & 0xffff);
    case 0x0409: // TB_ISBUTTONENABLED
        return get_bit(kTbEnabled);
    case 0x040a: // TB_ISBUTTONCHECKED
        return get_bit(kTbChecked);
    case 0x040b: // TB_ISBUTTONPRESSED
        return get_bit(kTbPressed);
    case 0x040c: // TB_ISBUTTONHIDDEN
        return get_bit(kTbHidden);
    case 0x040d: // TB_ISBUTTONINDETERMINATE
        return get_bit(kTbIndeterminate);
    case 0x0411: { // TB_SETSTATE (command, state)
        int i = tool_by_command(tb, wp);
        if (i >= 0)
            tb.buttons[size_t(i)].state = uint8_t(lp);
        return changed(i >= 0);
    }
    case 0x0412: { // TB_GETSTATE
        int i = tool_by_command(tb, wp);
        set_eax(c, i < 0 ? 0xffffffffu : tb.buttons[size_t(i)].state);
        return;
    }
    case 0x0413: { // TB_ADDBITMAP (images, TBADDBITMAP): the first new image's index
        if (!lp || !gm_valid(lp, 8)) {
            set_eax(c, 0xffffffffu);
            return;
        }
        int32_t first = 0;
        for (const auto &strip : tb.bitmaps)
            first += strip.second;
        tb.bitmaps.emplace_back(tool_bitmap(c, rd32(lp), rd32(lp + 4)), int32_t(wp));
        changed(true);
        set_eax(c, uint32_t(first));
        return;
    }
    case 0x042e: { // TB_REPLACEBITMAP (TBREPLACEBITMAP): the old strip's place, the new bitmap
        if (!lp || !gm_valid(lp, 20)) {
            set_eax(c, 0);
            return;
        }
        uint32_t old = tool_bitmap(c, rd32(lp), rd32(lp + 4));
        uint32_t now = tool_bitmap(c, rd32(lp + 8), rd32(lp + 12));
        int32_t count = int32_t(rd32(lp + 16));
        bool found = false;
        for (auto &strip : tb.bitmaps)
            if (strip.first == old) {
                strip = {now, count};
                found = true;
            }
        if (!found)
            tb.bitmaps.emplace_back(now, count);
        return changed(true);
    }
    case 0x0414:   // TB_ADDBUTTONSA (count, TBBUTTON array)
    case 0x0415: { // TB_INSERTBUTTONA (index, TBBUTTON)
        uint32_t n = msg == 0x0414 ? wp : 1;
        if (!lp || n > 1024 || !gm_valid(lp, n * 20))
            return changed(false);
        size_t at = msg == 0x0414 ? tb.buttons.size() : std::min<size_t>(wp, tb.buttons.size());
        for (uint32_t i = 0; i < n; ++i)
            tb.buttons.insert(tb.buttons.begin() + at + i, read_tool_button(lp + 20 * i));
        return changed(true);
    }
    case 0x0416: // TB_DELETEBUTTON (index)
        if (wp >= tb.buttons.size())
            return changed(false);
        tb.buttons.erase(tb.buttons.begin() + wp);
        return changed(true);
    case 0x0417: { // TB_GETBUTTON (index, TBBUTTON)
        if (wp >= tb.buttons.size() || !lp || !gm_valid(lp, 20)) {
            set_eax(c, 0);
            return;
        }
        const ToolButton &b = tb.buttons[wp];
        wr32(lp, uint32_t(b.image));
        wr32(lp + 4, b.command);
        wr8(lp + 8, b.state);
        wr8(lp + 9, b.style);
        wr16(lp + 10, 0);
        wr32(lp + 12, b.data);
        wr32(lp + 16, b.text);
        set_eax(c, 1);
        return;
    }
    case 0x0418: // TB_BUTTONCOUNT
        set_eax(c, uint32_t(tb.buttons.size()));
        return;
    case 0x0419: // TB_COMMANDTOINDEX
        set_eax(c, uint32_t(tool_by_command(tb, wp)));
        return;
    case 0x041d:   // TB_GETITEMRECT (index, rect)
    case 0x0433: { // TB_GETRECT (command, rect)
        int32_t r[4];
        int i = msg == 0x041d ? int(wp) : tool_by_command(tb, wp);
        bool ok = i >= 0 && tool_rect(tb, size_t(i), r) && lp && gm_valid(lp, 16);
        if (ok)
            for (int k = 0; k < 4; ++k)
                wr32(lp + 4 * k, uint32_t(r[k]));
        set_eax(c, ok);
        return;
    }
    case 0x041e: // TB_BUTTONSTRUCTSIZE
    case 0x0421: // TB_AUTOSIZE: the frame places the bar
    case 0x0424: // TB_SETTOOLTIPS: there are none
    case 0x0427: // TB_SETROWS
    case 0x043c: // TB_SETMAXTEXTROWS
        set_eax(c, 0);
        return;
    case 0x041f: // TB_SETBUTTONSIZE (0, width | height << 16)
        tb.button_w = int32_t(lp & 0xffff);
        tb.button_h = int32_t(lp >> 16);
        return changed(true);
    case 0x0420: // TB_SETBITMAPSIZE
        tb.image_w = int32_t(lp & 0xffff);
        tb.image_h = int32_t(lp >> 16);
        return changed(true);
    case 0x0423: // TB_GETTOOLTIPS
    case 0x041c: // TB_ADDSTRINGA: no text labels
    case 0x0429: // TB_GETBITMAPFLAGS: small images
        set_eax(c, 0);
        return;
    case 0x0425: // TB_SETPARENT: the window that hears the clicks
        set_eax(c, tb.owner);
        tb.owner = wp;
        return;
    case 0x0428: // TB_GETROWS
        set_eax(c, 1);
        return;
    case 0x042a: // TB_SETCMDID (index, command)
        if (wp < tb.buttons.size())
            tb.buttons[wp].command = lp;
        set_eax(c, wp < tb.buttons.size());
        return;
    case 0x042b: { // TB_CHANGEBITMAP (command, image)
        int i = tool_by_command(tb, wp);
        if (i >= 0)
            tb.buttons[size_t(i)].image = int32_t(lp & 0xffff);
        return changed(i >= 0);
    }
    case 0x042c: { // TB_GETBITMAP (command)
        int i = tool_by_command(tb, wp);
        set_eax(c, i < 0 ? 0 : uint32_t(tb.buttons[size_t(i)].image));
        return;
    }
    case 0x042f: // TB_SETINDENT
        tb.indent = int32_t(wp);
        return changed(true);
    case 0x043a: // TB_GETBUTTONSIZE
        set_eax(c, uint32_t(tb.button_w) | uint32_t(tb.button_h) << 16);
        return;
    }
    def_window_proc(c, w && w->unicode);
}

void add_class(const char *key, const char *name, void (*proc)(X86 *), uint32_t style,
               uint32_t brush, uint32_t *atom_out = nullptr) {
    WndClass wc;
    wc.style = style;
    wc.wndproc = imports_alloc_trampoline("USER32.dll", name, proc, 4);
    wc.name = key;
    wc.unicode = true;
    wc.hbrush = brush;
    wc.atom = 0xc000 + uint32_t(classes().size());
    std::string lower = key;
    for (char &ch : lower)
        ch = char(tolower(static_cast<unsigned char>(ch)));
    classes()[lower] = wc;
    classes()["#atom" + std::to_string(wc.atom)] = wc;
    if (atom_out)
        *atom_out = wc.atom;
}
} // namespace

void register_control_classes() {
    add_class("Button", "BUTTON window procedure", button_proc,
              0x4088 /* GLOBAL|PARENTDC|DBLCLKS */, 0);
    add_class("Edit", "EDIT window procedure", edit_proc, 0x4088, 0, &edit_class_atom);
    add_class("ComboBox", "COMBOBOX window procedure", combo_proc, 0x4088, 0);
    add_class("ComboLBox", "COMBOLBOX window procedure", list_proc,
              0x4808 /* GLOBAL|SAVEBITS|DBLCLKS */, 0, &list_class_atom);
    add_class("msctls_statusbar32", "STATUSBAR window procedure", status_bar_proc,
              0x4008 /* GLOBAL|DBLCLKS */, 0);
    add_class("ToolbarWindow32", "TOOLBAR window procedure", toolbar_proc, 0x4008, 0);
}
} // namespace user32
