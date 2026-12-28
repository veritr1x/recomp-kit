// xmidi.cpp - the XMIDI reader behind mss32's sequence API (see xmidi.h).
#include "xmidi.h"

#include <algorithm>
#include <string.h>

namespace {

uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

struct Chunk {
    const uint8_t *id = nullptr, *body = nullptr;
    uint32_t bytes = 0;
};

// The chunk at `at`, its body bounded by `end`, and the offset after it
// (bodies are padded to an even length).
bool chunk_at(const uint8_t *data, size_t end, size_t &at, Chunk &out) {
    if (end < 8 || at > end - 8)
        return false;
    uint32_t bytes = be32(data + at + 4);
    if (bytes > end - at - 8)
        return false;
    out = {data + at, data + at + 8, bytes};
    at += 8 + (size_t)bytes + (bytes & 1);
    at = std::min(at, end);
    return true;
}

bool is(const uint8_t *p, const char *id) {
    return memcmp(p, id, 4) == 0;
}

// Calls `fn` for each FORM XMID in the image, in order, until it returns true.
template <typename Fn> bool each_xmid(const uint8_t *data, size_t bytes, Fn fn) {
    size_t at = 0;
    Chunk c;
    while (chunk_at(data, bytes, at, c)) {
        if (c.bytes < 4)
            continue;
        if (is(c.id, "FORM") && is(c.body, "XMID")) {
            if (fn(c))
                return true;
        } else if (is(c.id, "CAT ") && is(c.body, "XMID")) {
            size_t inner = 4;
            Chunk form;
            while (chunk_at(c.body, c.bytes, inner, form))
                if (form.bytes >= 4 && is(form.id, "FORM") && is(form.body, "XMID") && fn(form))
                    return true;
        }
    }
    return false;
}

bool vlq(const uint8_t *b, size_t &at, size_t end, uint32_t &value) {
    value = 0;
    for (int i = 0; i < 4 && at < end; ++i) {
        uint8_t v = b[at++];
        value = (value << 7) | (v & 127);
        if (!(v & 128))
            return true;
    }
    return false;
}

// Controllers 110-120 are Miles's own (channel locks, callbacks, FOR/NEXT
// loops, indirect controller prefixes); a General MIDI synth would read them
// as undefined controllers, so they are not sent.
bool miles_controller(uint8_t number) {
    return number >= 110 && number <= 120;
}

bool parse_evnt(const uint8_t *b, size_t end, XmidiSequence &out) {
    // rank 0 sorts a note-off ahead of anything else at its tick, so a note
    // struck again on the tick its previous one ends is not cut short.
    struct Timed {
        XmidiEvent e;
        int rank;
    };
    std::vector<Timed> timed;
    uint32_t tick = 0, last = 0;
    size_t at = 0;
    bool ended = false;
    while (at < end && !ended) {
        if (b[at] < 0x80) {
            tick += b[at++];
            continue;
        }
        uint8_t status = b[at++];
        XmidiEvent e;
        e.tick = tick;
        if (status < 0xf0) {
            uint8_t high = status & 0xf0;
            uint32_t size = high == 0xc0 || high == 0xd0 ? 1 : 2;
            if (size > end - at)
                return false;
            e.message = status;
            for (uint32_t i = 0; i < size; ++i) {
                if (b[at] & 128)
                    return false;
                e.message |= (uint32_t)b[at++] << (8 + i * 8);
            }
            out.channels |= (uint16_t)(1u << (status & 15));
            if (high == 0xb0 && miles_controller((uint8_t)(e.message >> 8)))
                continue;
            if (high == 0x90) {
                uint32_t duration = 0;
                if (!vlq(b, at, end, duration))
                    return false;
                timed.push_back({e, 1});
                XmidiEvent off;
                off.tick = tick + duration;
                off.message = 0x80u | (status & 15) | (e.message & 0xff00);
                // A zero-length note still ends after it starts.
                timed.push_back({off, duration ? 0 : 1});
                last = std::max(last, off.tick);
                continue;
            }
        } else if (status == 0xff) {
            uint32_t size = 0;
            if (at == end)
                return false;
            uint8_t type = b[at++];
            if (!vlq(b, at, end, size) || size > end - at)
                return false;
            at += size;
            ended = type == 0x2f;
            continue;
        } else if (status == 0xf0 || status == 0xf7) {
            uint32_t size = 0;
            if (!vlq(b, at, end, size) || size > end - at)
                return false;
            if (status == 0xf0)
                e.sysex.push_back(0xf0);
            e.sysex.insert(e.sysex.end(), b + at, b + at + size);
            at += size;
        } else {
            return false;
        }
        timed.push_back({std::move(e), 1});
    }
    std::stable_sort(timed.begin(), timed.end(), [](const Timed &a, const Timed &b) {
        return a.e.tick != b.e.tick ? a.e.tick < b.e.tick : a.rank < b.rank;
    });
    out.events.reserve(timed.size());
    for (auto &t : timed)
        out.events.push_back(std::move(t.e));
    out.ticks = std::max(tick, last);
    return true;
}

} // namespace

uint32_t xmidi_image_bytes(const uint8_t *data, size_t available) {
    size_t at = 0;
    Chunk c;
    if (!chunk_at(data, available, at, c) || c.bytes < 4)
        return 0;
    if (is(c.id, "FORM") && is(c.body, "XDIR")) {
        // The sequences follow the directory as a sibling CAT.
        if (!chunk_at(data, available, at, c) || c.bytes < 4 || !is(c.id, "CAT ") ||
            !is(c.body, "XMID"))
            return 0;
    } else if (!(is(c.id, "FORM") || is(c.id, "CAT ")) || !is(c.body, "XMID")) {
        return 0;
    }
    return at <= UINT32_MAX ? (uint32_t)at : 0;
}

uint32_t xmidi_sequence_count(const uint8_t *data, size_t bytes) {
    uint32_t n = 0;
    each_xmid(data, bytes, [&](const Chunk &) {
        ++n;
        return false;
    });
    return n;
}

bool xmidi_parse(const uint8_t *data, size_t bytes, uint32_t index, XmidiSequence &out) {
    out = XmidiSequence{};
    bool ok = false;
    each_xmid(data, bytes, [&](const Chunk &form) {
        if (index--)
            return false;
        size_t at = 4;
        Chunk c;
        while (chunk_at(form.body, form.bytes, at, c))
            if (is(c.id, "EVNT")) {
                ok = parse_evnt(c.body, c.bytes, out);
                break;
            }
        return true;
    });
    if (!ok)
        out = XmidiSequence{};
    return ok;
}
