// codepage.h - Windows-1252, the ANSI code page the runtime reports
// (GetACP), to and from the UTF-8 the runtime keeps text in. A program
// calling the ANSI ("A") window and text functions passes its strings in
// that code page: an accented letter is one byte, which read as UTF-8 is
// not a character at all and was drawn as '?'.
#pragma once
#include <cstdint>
#include <string>

// The 0x80..0x9f row, where Windows-1252 differs from Latin-1; 0 is unused.
inline uint16_t cp1252_high(uint8_t b) {
    static const uint16_t row[32] = {
        0x20ac, 0,      0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021, 0x02c6, 0x2030, 0x0160,
        0x2039, 0x0152, 0,      0x017d, 0,      0,      0x2018, 0x2019, 0x201c, 0x201d, 0x2022,
        0x2013, 0x2014, 0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0,      0x017e, 0x0178};
    return b >= 0x80 && b < 0xa0 ? row[b - 0x80] : b;
}

inline std::string cp1252_to_utf8(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (unsigned char b : in) {
        uint32_t ch = cp1252_high(b);
        if (!ch)
            ch = '?';
        if (ch < 0x80) {
            out += char(ch);
        } else if (ch < 0x800) {
            out += char(0xc0 | ch >> 6);
            out += char(0x80 | (ch & 0x3f));
        } else {
            out += char(0xe0 | ch >> 12);
            out += char(0x80 | (ch >> 6 & 0x3f));
            out += char(0x80 | (ch & 0x3f));
        }
    }
    return out;
}

// Characters Windows-1252 has no byte for become '?', as WideCharToMultiByte does.
inline std::string utf8_to_cp1252(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        unsigned char b = static_cast<unsigned char>(in[i]);
        uint32_t ch = b, n = 1;
        if (b >= 0xf0 && i + 3 < in.size()) {
            ch = (b & 7u) << 18 | (in[i + 1] & 0x3fu) << 12 | (in[i + 2] & 0x3fu) << 6 |
                 (in[i + 3] & 0x3fu);
            n = 4;
        } else if (b >= 0xe0 && i + 2 < in.size()) {
            ch = (b & 0xfu) << 12 | (in[i + 1] & 0x3fu) << 6 | (in[i + 2] & 0x3fu);
            n = 3;
        } else if (b >= 0xc0 && i + 1 < in.size()) {
            ch = (b & 0x1fu) << 6 | (in[i + 1] & 0x3fu);
            n = 2;
        }
        i += n;
        if (ch < 0x80 || (ch >= 0xa0 && ch < 0x100)) {
            out += char(ch);
            continue;
        }
        char byte = '?';
        for (uint32_t k = 0x80; k < 0xa0; ++k)
            if (cp1252_high(uint8_t(k)) == ch)
                byte = char(k);
        out += byte;
    }
    return out;
}
