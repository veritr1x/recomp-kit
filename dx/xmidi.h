// xmidi.h - Miles XMIDI sequences, flattened into timed MIDI messages.
//
// An XMIDI image is IFF: an optional FORM XDIR (its INFO counts the
// sequences), then a CAT XMID holding one FORM XMID per sequence, or a lone
// FORM XMID. Each FORM XMID has an EVNT chunk, and may have TIMB and RBRN
// chunks, which only matter to synths that load timbres and are skipped.
//
// EVNT differs from a Standard MIDI track in three ways: there is no running
// status; a delay is a run of bytes below 0x80 that are summed rather than a
// VLQ; and a note-on carries its duration as a VLQ, with no note-off in the
// stream. Time is in ticks of a fixed 120 Hz clock. The tempo meta events
// MIDIFORM leaves behind are already baked into those ticks and are ignored.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <vector>

struct XmidiEvent {
    uint32_t tick = 0;
    uint32_t message = 0; // a packed short message, or 0 for a sysex
    std::vector<uint8_t> sysex;
};

struct XmidiSequence {
    std::vector<XmidiEvent> events; // in play order, note-offs included
    uint32_t ticks = 0;             // the length: end of track or the last note-off
    uint16_t channels = 0;          // bit n: channel n is used
};

constexpr uint32_t XMIDI_HZ = 120;

// The bytes an image spans from its first chunk header, reading no further
// than `available`; 0 when it is not XMIDI.
uint32_t xmidi_image_bytes(const uint8_t *data, size_t available);

// How many sequences the image holds.
uint32_t xmidi_sequence_count(const uint8_t *data, size_t bytes);

// Sequence `index` of the image. Fails on a malformed or truncated EVNT.
bool xmidi_parse(const uint8_t *data, size_t bytes, uint32_t index, XmidiSequence &out);
