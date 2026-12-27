// dsound_capture.cpp - DirectSound capture (DirectSoundCaptureCreate,
// IDirectSoundCapture, IDirectSoundCaptureBuffer) and the waveIn device count.
//
// Two configurations, chosen by `[audio] capture` in game.toml:
//
// "none" (the default): there is no recording device. DirectSoundCaptureCreate
// answers DSERR_NODRIVER with a NULL interface and waveInGetNumDevs says 0, as
// Windows does on a machine with no capture hardware.
//
// "silent": one recording device that is present and records silence, as a
// Windows sound card's input does with nothing plugged into it. The host
// microphone is never opened. A capture buffer is guest memory whose capture
// position advances on the guest clock (host_millis) at the format's byte
// rate; Lock hands out the captured range filled with silence (0 for 16-bit
// PCM, 0x80 for 8-bit). This is for a game that cannot start without a
// capture device, for instance one whose voice-chat set-up prints a failed
// DirectSoundCaptureCreate's HRESULT through "%s" and so faults reading it as
// a string.
//
// waveInGetNumDevs agrees with DirectSound (1 or 0), waveInGetDevCapsA
// describes the device, and waveInOpen reports it busy (MMSYSERR_ALLOCATED):
// the only recording API modelled is DirectSound capture. The mixer stays
// absent, so a game leaves the OS input level alone.
//
// All state is touched only by the guest baton holder.
#include "com.h"
#include "dx.h"
#include "game_config.h"
#include "../runtime/memory.h"
#include "../runtime/win32.h"

#include <cstring>
#include <iterator>
#include <map>

#ifndef RECOMP_AUDIO_CAPTURE_SILENT
#define RECOMP_AUDIO_CAPTURE_SILENT 0
#endif

namespace {

const uint32_t DSERR_BADFORMAT = MAKE_DSHRESULT(100);
const uint32_t DSERR_ALREADYINITIALIZED = MAKE_DSHRESULT(130);
const uint32_t MMSYSERR_NOERROR = 0, MMSYSERR_BADDEVICEID = 2, MMSYSERR_ALLOCATED = 4,
               MMSYSERR_INVALPARAM = 11;
const uint32_t WAVE_MAPPER = 0xffffffffu;
const uint32_t DSCBSTART_LOOPING = 1, DSCBLOCK_ENTIREBUFFER = 1;
const uint32_t DSCBSTATUS_CAPTURING = 1, DSCBSTATUS_LOOPING = 2;
// WAVE_FORMAT_1M08 .. WAVE_FORMAT_4S16: 11, 22 and 44 kHz, mono and stereo, 8 and 16 bit.
const uint32_t kWaveFormats = 0xfff;
const char kDeviceName[] = "Recording device (silent)";

int g_override = -1;
bool silent_enabled() {
    return g_override < 0 ? RECOMP_AUDIO_CAPTURE_SILENT != 0 : g_override != 0;
}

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
const uint8_t IID_IDirectSoundCapture_[16] =
    IID_BYTES(0xb0210781, 0x89cd, 0x11d0, 0xaf, 0x08, 0x00, 0xa0, 0xc9, 0x25, 0xcd, 0x16);
const uint8_t IID_IDirectSoundCaptureBuffer_[16] =
    IID_BYTES(0xb0210782, 0x89cd, 0x11d0, 0xaf, 0x08, 0x00, 0xa0, 0xc9, 0x25, 0xcd, 0x16);
// DSDEVID_DefaultCapture and DSDEVID_DefaultVoiceCapture: the one device.
const uint8_t DSDEVID_DefaultCapture_[16] =
    IID_BYTES(0xdef00001, 0x9c6d, 0x47ed, 0xaa, 0xf1, 0x4d, 0xda, 0x8f, 0x2b, 0x5c, 0x03);
const uint8_t DSDEVID_DefaultVoiceCapture_[16] =
    IID_BYTES(0xdef00003, 0x9c6d, 0x47ed, 0xaa, 0xf1, 0x4d, 0xda, 0x8f, 0x2b, 0x5c, 0x03);
#undef IID_BYTES

// One capture buffer. The ComObj is its identity and refcount; the rest lives
// here, keyed by object id.
struct Capture {
    uint32_t mem = 0;   // guest address of the ring
    uint32_t bytes = 0; // its size
    uint8_t wfx[18] = {};
    uint32_t block = 1;      // nBlockAlign
    uint32_t byte_rate = 0;  // nSamplesPerSec * nBlockAlign
    uint8_t silence = 0;     // 0x80 for 8-bit PCM
    bool capturing = false;  // Start was called and the end was not reached
    bool looping = false;    // DSCBSTART_LOOPING
    uint32_t started_ms = 0; // guest clock at Start
    uint32_t start_pos = 0;  // capture position at Start
    uint32_t stopped_pos = 0;
};
std::map<uint32_t, Capture> &captures() {
    static std::map<uint32_t, Capture> m;
    return m;
}
Capture *capture_of(X86 *c) {
    ComObj *o = com_this_arg(c, IF_DSCAPTUREBUFFER);
    if (!o)
        return nullptr;
    auto it = captures().find(o->id);
    return it == captures().end() ? nullptr : &it->second;
}

// The capture position now, advancing the state when a non-looping buffer
// reaches its end (capture stops there, as on Windows).
uint32_t position(Capture &b) {
    if (!b.capturing)
        return b.stopped_pos;
    uint64_t elapsed = uint32_t(host_millis() - b.started_ms);
    uint64_t moved = elapsed * b.byte_rate / 1000;
    moved -= moved % b.block;
    uint64_t pos = b.start_pos + moved;
    if (!b.looping && pos >= b.bytes) {
        b.capturing = false;
        b.stopped_pos = 0;
        return 0;
    }
    return uint32_t(pos % b.bytes);
}

void fill_silence(const Capture &b, uint32_t off, uint32_t n) {
    std::memset(gm_ptr(b.mem + off), b.silence, n);
}

bool guid_is(uint32_t guid, const uint8_t want[16]) {
    return gm_valid(guid, 16) && std::memcmp(gm_ptr(guid), want, 16) == 0;
}

// ---------------------------------------------------------------------------
// DSOUND.dll exports
// ---------------------------------------------------------------------------
// DirectSoundCaptureCreate(lpGuid, ppDSC, pUnkOuter), and ...Create8, which
// makes the same object (IDirectSoundCapture8 is IDirectSoundCapture).
void DirectSoundCaptureCreate(X86 *c) {
    uint32_t guid = arg(c, 0), out = arg(c, 1), outer = arg(c, 2);
    if (!out || !gm_valid(out, 4)) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    wr32(out, 0);
    if (!silent_enabled()) {
        com_ret(c, DSERR_NODRIVER);
        return;
    }
    if (outer) {
        com_ret(c, CLASS_E_NOAGGREGATION);
        return;
    }
    if (guid && !guid_is(guid, DSDEVID_DefaultCapture_) &&
        !guid_is(guid, DSDEVID_DefaultVoiceCapture_)) {
        com_ret(c, DSERR_NODRIVER);
        return;
    }
    ComObj *o = com_new(K_DSCAPTURE);
    uint32_t view = com_view(o, IF_DSCAPTURE);
    if (!view) {
        com_release(o);
        com_ret(c, E_OUTOFMEMORY);
        return;
    }
    wr32(out, view);
    com_ret(c, DS_OK);
}

// ---------------------------------------------------------------------------
// IDirectSoundCapture
// ---------------------------------------------------------------------------
// CreateCaptureBuffer(lpcDSCBufferDesc, ppDSCBuffer, pUnkOuter). The
// descriptor is DSCBUFFERDESC1 (0x14 bytes) or the DirectX 8 DSCBUFFERDESC
// (0x1c, whose effects list must be empty here); PCM formats only.
void DSC_CreateCaptureBuffer(X86 *c) {
    uint32_t desc = arg(c, 1), out = arg(c, 2), outer = arg(c, 3);
    if (!com_this_arg(c, IF_DSCAPTURE) || !out || !gm_valid(out, 4)) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    wr32(out, 0);
    if (outer) {
        com_ret(c, CLASS_E_NOAGGREGATION);
        return;
    }
    if (!desc || !gm_valid(desc, 0x14)) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    uint32_t size = rd32(desc);
    uint32_t bytes = rd32(desc + 8), wfx = rd32(desc + 16);
    bool fx = size == 0x1c && gm_valid(desc, 0x1c) && rd32(desc + 20) != 0;
    if ((size != 0x14 && size != 0x1c) || fx || !wfx || !gm_valid(wfx, 16) || !bytes) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    uint16_t tag = rd16(wfx), channels = rd16(wfx + 2), align = rd16(wfx + 12),
             bits = rd16(wfx + 14);
    uint32_t rate = rd32(wfx + 4);
    if (tag != 1 || (channels != 1 && channels != 2) || (bits != 8 && bits != 16) || !rate ||
        rate > 192000 || align != channels * bits / 8) {
        com_ret(c, DSERR_BADFORMAT);
        return;
    }
    if (bytes < align || bytes > (64u << 20)) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    bytes -= bytes % align;
    Capture b;
    b.mem = heap_alloc(bytes, true);
    if (!b.mem) {
        com_ret(c, E_OUTOFMEMORY);
        return;
    }
    b.bytes = bytes;
    std::memcpy(b.wfx, gm_ptr(wfx), 16);
    b.wfx[16] = b.wfx[17] = 0; // cbSize: plain PCM carries no extra bytes
    b.block = align;
    b.byte_rate = rate * align;
    b.silence = bits == 8 ? 0x80 : 0;
    fill_silence(b, 0, bytes);
    ComObj *o = com_new(K_DSCBUFFER);
    uint32_t view = com_view(o, IF_DSCAPTUREBUFFER);
    if (!view) {
        heap_free(b.mem);
        com_release(o);
        com_ret(c, E_OUTOFMEMORY);
        return;
    }
    captures()[o->id] = b;
    wr32(out, view);
    com_ret(c, DS_OK);
}

// GetCaps(DSCCAPS*): one device with every standard PCM format, two channels.
void DSC_GetCaps(X86 *c) {
    uint32_t caps = arg(c, 1);
    if (!caps || !gm_valid(caps, 16) || rd32(caps) < 16) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    wr32(caps + 4, 0);
    wr32(caps + 8, kWaveFormats);
    wr32(caps + 12, 2);
    com_ret(c, DS_OK);
}

// Initialize(lpcGUID): the object from DirectSoundCaptureCreate already is.
void DSC_Initialize(X86 *c) {
    com_ret(c, DSERR_ALREADYINITIALIZED);
}

const ComMethod g_dscapture[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"CreateCaptureBuffer", 4, DSC_CreateCaptureBuffer},
    {"GetCaps", 2, DSC_GetCaps},
    {"Initialize", 2, DSC_Initialize},
};

// ---------------------------------------------------------------------------
// IDirectSoundCaptureBuffer
// ---------------------------------------------------------------------------
// GetCaps(DSCBCAPS*): {dwSize, dwFlags, dwBufferBytes, dwReserved}.
void DSCB_GetCaps(X86 *c) {
    Capture *b = capture_of(c);
    uint32_t caps = arg(c, 1);
    if (!b || !caps || !gm_valid(caps, 16) || rd32(caps) < 16) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    wr32(caps + 4, 0);
    wr32(caps + 8, b->bytes);
    wr32(caps + 12, 0);
    com_ret(c, DS_OK);
}

// GetCurrentPosition(pdwCapturePosition, pdwReadPosition). The read cursor
// is the capture cursor: nothing is in flight between device and buffer.
void DSCB_GetCurrentPosition(X86 *c) {
    Capture *b = capture_of(c);
    uint32_t cap = arg(c, 1), rd = arg(c, 2);
    if (!b || (cap && !gm_valid(cap, 4)) || (rd && !gm_valid(rd, 4))) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    uint32_t pos = position(*b);
    if (cap)
        wr32(cap, pos);
    if (rd)
        wr32(rd, pos);
    com_ret(c, DS_OK);
}

// GetFormat(lpwfxFormat, dwSizeAllocated, lpdwSizeWritten). A NULL format
// asks for the size.
void DSCB_GetFormat(X86 *c) {
    Capture *b = capture_of(c);
    uint32_t wfx = arg(c, 1), size = arg(c, 2), written = arg(c, 3);
    if (!b || (written && !gm_valid(written, 4))) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    if (!wfx) {
        if (!written) {
            com_ret(c, DSERR_INVALIDPARAM);
            return;
        }
        wr32(written, sizeof b->wfx);
        com_ret(c, DS_OK);
        return;
    }
    uint32_t n = size < sizeof b->wfx ? size : uint32_t(sizeof b->wfx);
    if (!gm_valid(wfx, n ? n : 1)) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    std::memcpy(gm_ptr(wfx), b->wfx, n);
    if (written)
        wr32(written, n);
    com_ret(c, DS_OK);
}

void DSCB_GetStatus(X86 *c) {
    Capture *b = capture_of(c);
    uint32_t out = arg(c, 1);
    if (!b || !out || !gm_valid(out, 4)) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    position(*b); // a non-looping buffer may have reached its end
    uint32_t status = 0;
    if (b->capturing)
        status = DSCBSTATUS_CAPTURING | (b->looping ? DSCBSTATUS_LOOPING : 0);
    wr32(out, status);
    com_ret(c, DS_OK);
}

void DSCB_Initialize(X86 *c) {
    com_ret(c, DSERR_ALREADYINITIALIZED);
}

// Lock(dwOffset, dwBytes, ppvAudioPtr1, pdwAudioBytes1, ppvAudioPtr2,
// pdwAudioBytes2, dwFlags). The device "wrote" silence into the range.
void DSCB_Lock(X86 *c) {
    Capture *b = capture_of(c);
    uint32_t off = arg(c, 1), n = arg(c, 2), p1 = arg(c, 3), n1 = arg(c, 4), p2 = arg(c, 5),
             n2 = arg(c, 6), flags = arg(c, 7);
    if (!b || !p1 || !n1 || !gm_valid(p1, 4) || !gm_valid(n1, 4) || (p2 && !gm_valid(p2, 4)) ||
        (n2 && !gm_valid(n2, 4))) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    if (flags & DSCBLOCK_ENTIREBUFFER) {
        off = 0;
        n = b->bytes;
    }
    if (off >= b->bytes || !n || n > b->bytes) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    uint32_t first = n <= b->bytes - off ? n : b->bytes - off;
    uint32_t second = n - first;
    fill_silence(*b, off, first);
    wr32(p1, b->mem + off);
    wr32(n1, first);
    if (second)
        fill_silence(*b, 0, second);
    if (p2)
        wr32(p2, second ? b->mem : 0);
    if (n2)
        wr32(n2, second);
    com_ret(c, DS_OK);
}

void DSCB_Start(X86 *c) {
    Capture *b = capture_of(c);
    if (!b) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    uint32_t flags = arg(c, 1);
    uint32_t pos = position(*b);
    b->start_pos = pos;
    b->stopped_pos = pos;
    b->started_ms = host_millis();
    b->looping = (flags & DSCBSTART_LOOPING) != 0;
    b->capturing = true;
    com_ret(c, DS_OK);
}

void DSCB_Stop(X86 *c) {
    Capture *b = capture_of(c);
    if (!b) {
        com_ret(c, DSERR_INVALIDPARAM);
        return;
    }
    b->stopped_pos = position(*b);
    b->capturing = false;
    com_ret(c, DS_OK);
}

void DSCB_Unlock(X86 *c) {
    com_ret(c, capture_of(c) ? DS_OK : DSERR_INVALIDPARAM);
}

const ComMethod g_dscbuffer[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"GetCaps", 2, DSCB_GetCaps},
    {"GetCurrentPosition", 3, DSCB_GetCurrentPosition},
    {"GetFormat", 4, DSCB_GetFormat},
    {"GetStatus", 2, DSCB_GetStatus},
    {"Initialize", 3, DSCB_Initialize},
    {"Lock", 8, DSCB_Lock},
    {"Start", 2, DSCB_Start},
    {"Stop", 1, DSCB_Stop},
    {"Unlock", 5, DSCB_Unlock},
};

void dscbuffer_destroy(ComObj *o) {
    auto it = captures().find(o->id);
    if (it == captures().end())
        return;
    if (it->second.mem)
        heap_free(it->second.mem);
    captures().erase(it);
}

// ---------------------------------------------------------------------------
// WINMM.dll: the waveIn side of the same device.
// ---------------------------------------------------------------------------
void waveInGetNumDevs(X86 *c) {
    set_eax(c, silent_enabled() ? 1 : 0);
}

// waveInGetDevCapsA(uDeviceID, pwic, cbwic): WAVEINCAPSA is wMid, wPid,
// vDriverVersion, szPname[32], dwFormats, wChannels, wReserved1 (48 bytes).
void waveInGetDevCapsA(X86 *c) {
    uint32_t id = arg(c, 0), caps = arg(c, 1), size = arg(c, 2);
    if (!silent_enabled() || (id != 0 && id != WAVE_MAPPER)) {
        set_eax(c, MMSYSERR_BADDEVICEID);
        return;
    }
    if (!caps || !size || !gm_valid(caps, size)) {
        set_eax(c, MMSYSERR_INVALPARAM);
        return;
    }
    uint8_t full[48] = {};
    full[0] = 1;    // wMid: MM_MICROSOFT
    full[2] = 0x65; // wPid: MM_MSFT_GENERIC_WAVEIN
    full[4] = 1;    // vDriverVersion 1.0 (low byte minor, high byte major)
    full[5] = 0;
    std::memcpy(full + 8, kDeviceName, sizeof kDeviceName);
    std::memcpy(full + 40, &kWaveFormats, 4);
    full[44] = 2; // wChannels
    std::memcpy(gm_ptr(caps), full, size < sizeof full ? size : sizeof full);
    set_eax(c, MMSYSERR_NOERROR);
}

// waveInOpen(phwi, uDeviceID, pwfx, dwCallback, dwInstance, fdwOpen): the
// device exists but is only reachable through DirectSound capture.
void waveInOpen(X86 *c) {
    uint32_t out = arg(c, 0), id = arg(c, 1);
    if (out && gm_valid(out, 4))
        wr32(out, 0);
    if (!silent_enabled() || (id != 0 && id != WAVE_MAPPER)) {
        set_eax(c, MMSYSERR_BADDEVICEID);
        return;
    }
    set_eax(c, MMSYSERR_ALLOCATED);
}

const ImportShim g_capture_exports[] = {
    {"DSOUND.dll", "ord6", 3, DirectSoundCaptureCreate},
    {"DSOUND.dll", "DirectSoundCaptureCreate", 3, DirectSoundCaptureCreate},
    {"DSOUND.dll", "ord12", 3, DirectSoundCaptureCreate},
    {"DSOUND.dll", "DirectSoundCaptureCreate8", 3, DirectSoundCaptureCreate},
    {"WINMM.dll", "waveInGetNumDevs", 0, waveInGetNumDevs},
    {"WINMM.dll", "waveInGetDevCapsA", 3, waveInGetDevCapsA},
    {"WINMM.dll", "waveInOpen", 6, waveInOpen},
};

} // namespace

void dsound_capture_enable_for_test(int mode) {
    g_override = mode;
}

void dsound_capture_reset() {
    // The rings lived in the arena mem_init discarded.
    captures().clear();
}

void dsound_capture_register() {
    static bool done = false;
    if (done)
        return;
    done = true;
    com_define(IF_DSCAPTURE, "DSOUND.dll", "IDirectSoundCapture", g_dscapture,
               std::size(g_dscapture));
    com_define(IF_DSCAPTUREBUFFER, "DSOUND.dll", "IDirectSoundCaptureBuffer", g_dscbuffer,
               std::size(g_dscbuffer));
    com_bind(IF_DSCAPTURE, K_DSCAPTURE);
    com_bind(IF_DSCAPTUREBUFFER, K_DSCBUFFER);
    com_register_iid(IF_DSCAPTURE, IID_IDirectSoundCapture_);
    com_register_iid(IF_DSCAPTUREBUFFER, IID_IDirectSoundCaptureBuffer_);
    com_set_destructor(K_DSCBUFFER, dscbuffer_destroy);
    imports_register(g_capture_exports, std::size(g_capture_exports));
}
