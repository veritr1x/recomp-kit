// DirectSound capture and the waveIn count (dx/dsound_capture.cpp), driven as
// recompiled code calls them, against an explicitly advanced clock.
//
// Two configurations: `[audio] capture = "none"` (the kit's default: no
// recording device, DirectSoundCaptureCreate says DSERR_NODRIVER) and
// "silent" (a recording device that is present and records silence, as a
// Windows sound card's input does with nothing plugged in).
#include "../dx.h"
#include "../../runtime/imports.h"
#include "../../runtime/memory.h"
#include "../../runtime/win32.h"
#include "guest_abi.h"

#include <cstring>

static uint32_t now_ms;
static uint32_t clock_ms() {
    return now_ms;
}

#ifndef CHECK
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(x)) {                                                                                \
            ++g_failures;                                                                          \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x);                                        \
        }                                                                                          \
    } while (0)
#endif
#ifndef CHECK_EQ
#define CHECK_EQ(a, b) CHECK((a) == (b))
#endif

static const uint32_t DSERR_NODRIVER_ = 0x88780078u;
static const uint32_t DSERR_BADFORMAT_ = 0x88780064u;
static const uint32_t DSERR_INVALIDPARAM_ = 0x80070057u;
static const uint32_t DSERR_ALREADYINITIALIZED_ = 0x88780082u;

// IDirectSoundCapture and IDirectSoundCaptureBuffer slots (dsound.h).
enum { QI = 0, ADDREF = 1, RELEASE = 2 };
enum { DSC_CreateCaptureBuffer = 3, DSC_GetCaps = 4, DSC_Initialize = 5 };
enum {
    DSCB_GetCaps = 3,
    DSCB_GetCurrentPosition = 4,
    DSCB_GetFormat = 5,
    DSCB_GetStatus = 6,
    DSCB_Initialize = 7,
    DSCB_Lock = 8,
    DSCB_Start = 9,
    DSCB_Stop = 10,
    DSCB_Unlock = 11,
};

// WAVEFORMATEX at `at`: PCM, `ch` channels, `bits`, `rate`.
static void put_wfx(uint32_t at, uint16_t tag, uint16_t ch, uint32_t rate, uint16_t bits) {
    uint16_t align = uint16_t(ch * bits / 8);
    wr16(at + 0, tag);
    wr16(at + 2, ch);
    wr32(at + 4, rate);
    wr32(at + 8, rate * align);
    wr16(at + 12, align);
    wr16(at + 14, bits);
    wr16(at + 16, 0);
}
// DSCBUFFERDESC (`size` 0x1c, the DirectX 8 layout, or 0x14, DSCBUFFERDESC1).
static void put_desc(uint32_t at, uint32_t size, uint32_t bytes, uint32_t wfx) {
    for (uint32_t i = 0; i < 0x1c; i += 4)
        wr32(at + i, 0);
    wr32(at + 0, size);
    wr32(at + 8, bytes);
    wr32(at + 16, wfx);
}

// The kit's default: no recording device anywhere.
static void test_no_capture_device() {
    dsound_capture_enable_for_test(0);
    uint32_t create = tramp("DSOUND.dll", "ord6");
    CHECK(create != 0);
    wr32(sc(0), 0x1234);
    CHECK_EQ(call_shim(create, {0, sc(0), 0}), DSERR_NODRIVER_);
    CHECK_EQ(rd32(sc(0)), 0u);
    CHECK_EQ(call_shim(tramp("DSOUND.dll", "DirectSoundCaptureCreate"), {0, sc(0), 0}),
             DSERR_NODRIVER_);
    CHECK_EQ(call_shim(tramp("WINMM.dll", "waveInGetNumDevs"), {}), 0u);
    // waveInGetDevCapsA(0, caps, 48): MMSYSERR_BADDEVICEID.
    CHECK_EQ(call_shim(tramp("WINMM.dll", "waveInGetDevCapsA"), {0, sc(0x100), 48}), 2u);
    dsound_capture_enable_for_test(-1);
}

// A voice-chat recorder's calls, in the usual order: DirectSoundCaptureCreate
// (NULL, &dsc, NULL) at start-up; when the player talks, CreateCaptureBuffer
// with a 0x1c-byte DSCBUFFERDESC and Start(DSCBSTART_LOOPING); then each frame
// GetCurrentPosition, Lock and Unlock of what was captured since the last read.
static void test_silent_capture_device() {
    dsound_capture_enable_for_test(1);
    CHECK_EQ(call_shim(tramp("WINMM.dll", "waveInGetNumDevs"), {}), 1u);
    CHECK_EQ(call_shim(tramp("WINMM.dll", "waveInGetDevCapsA"), {0, sc(0x100), 48}), 0u);
    CHECK_EQ(rd16(sc(0x100 + 44)), 2u); // wChannels
    CHECK(rd32(sc(0x100 + 40)) != 0);   // dwFormats
    CHECK(rd8(sc(0x100 + 8)) != 0);     // szPname
    CHECK_EQ(call_shim(tramp("WINMM.dll", "waveInGetDevCapsA"), {1, sc(0x100), 48}), 2u);
    // waveInOpen on the one device: it is busy (MMSYSERR_ALLOCATED), no handle.
    wr32(sc(0x140), 0x1234);
    CHECK_EQ(call_shim(tramp("WINMM.dll", "waveInOpen"), {sc(0x140), 0, sc(0x180), 0, 0, 0}), 4u);
    CHECK_EQ(rd32(sc(0x140)), 0u);

    uint32_t create = tramp("DSOUND.dll", "ord6");
    wr32(sc(0), 0);
    CHECK_EQ(call_shim(create, {0, sc(0), 0}), 0u);
    uint32_t dsc = rd32(sc(0));
    CHECK(dsc != 0);
    if (!dsc)
        return;
    // Aggregation is refused; an unknown device GUID is not a device.
    CHECK_EQ(call_shim(create, {0, sc(4), 0x1000}), 0x80040110u);
    for (uint32_t i = 0; i < 16; ++i)
        wr8(sc(0x40) + i, uint8_t(0xa0 + i));
    CHECK_EQ(call_shim(create, {sc(0x40), sc(4), 0}), DSERR_NODRIVER_);
    // DirectSoundCaptureCreate8 (ordinal 12) makes the same device.
    CHECK_EQ(call_shim(tramp("DSOUND.dll", "ord12"), {0, sc(4), 0}), 0u);
    if (rd32(sc(4)))
        call_method(rd32(sc(4)), RELEASE);

    wr32(sc(0x20), 16);
    CHECK_EQ(call_method(dsc, DSC_GetCaps, {sc(0x20)}), 0u);
    CHECK_EQ(rd32(sc(0x2c)), 2u); // dwChannels
    CHECK_EQ(call_method(dsc, DSC_Initialize, {0}), DSERR_ALREADYINITIALIZED_);

    // 22050 Hz mono 16-bit, a 1 s ring.
    uint32_t wfx = sc(0x200), desc = sc(0x240);
    put_wfx(wfx, 1, 1, 22050, 16);
    // Bad descriptors first: wrong size, no format, non-PCM, zero bytes.
    put_desc(desc, 0x10, 44100, wfx);
    CHECK_EQ(call_method(dsc, DSC_CreateCaptureBuffer, {desc, sc(8), 0}), DSERR_INVALIDPARAM_);
    put_desc(desc, 0x1c, 44100, 0);
    CHECK_EQ(call_method(dsc, DSC_CreateCaptureBuffer, {desc, sc(8), 0}), DSERR_INVALIDPARAM_);
    put_wfx(wfx, 0x55, 1, 22050, 16);
    put_desc(desc, 0x1c, 44100, wfx);
    CHECK_EQ(call_method(dsc, DSC_CreateCaptureBuffer, {desc, sc(8), 0}), DSERR_BADFORMAT_);
    put_wfx(wfx, 1, 1, 22050, 16);
    put_desc(desc, 0x1c, 0, wfx);
    CHECK_EQ(call_method(dsc, DSC_CreateCaptureBuffer, {desc, sc(8), 0}), DSERR_INVALIDPARAM_);

    put_desc(desc, 0x1c, 44100, wfx);
    wr32(sc(8), 0);
    CHECK_EQ(call_method(dsc, DSC_CreateCaptureBuffer, {desc, sc(8), 0}), 0u);
    uint32_t buf = rd32(sc(8));
    CHECK(buf != 0);
    if (!buf)
        return;
    // The DirectX 7 descriptor size works too.
    put_desc(desc, 0x14, 4410, wfx);
    CHECK_EQ(call_method(dsc, DSC_CreateCaptureBuffer, {desc, sc(12), 0}), 0u);
    if (rd32(sc(12)))
        call_method(rd32(sc(12)), RELEASE);

    CHECK_EQ(call_method(buf, DSCB_Initialize, {dsc, desc}), DSERR_ALREADYINITIALIZED_);
    wr32(sc(0x60), 16);
    CHECK_EQ(call_method(buf, DSCB_GetCaps, {sc(0x60)}), 0u);
    CHECK_EQ(rd32(sc(0x68)), 44100u); // dwBufferBytes
    // GetFormat: the size alone, then the format.
    wr32(sc(0x70), 0);
    CHECK_EQ(call_method(buf, DSCB_GetFormat, {0, 0, sc(0x70)}), 0u);
    CHECK_EQ(rd32(sc(0x70)), 18u);
    CHECK_EQ(call_method(buf, DSCB_GetFormat, {sc(0x80), 18, sc(0x70)}), 0u);
    CHECK_EQ(rd32(sc(0x80 + 4)), 22050u);
    CHECK_EQ(rd16(sc(0x80 + 12)), 2u);

    // Stopped: the positions don't move.
    now_ms = 1000;
    wr32(sc(0x90), 0xffffffffu);
    CHECK_EQ(call_method(buf, DSCB_GetStatus, {sc(0x90)}), 0u);
    CHECK_EQ(rd32(sc(0x90)), 0u);
    CHECK_EQ(call_method(buf, DSCB_GetCurrentPosition, {sc(0x94), sc(0x98)}), 0u);
    CHECK_EQ(rd32(sc(0x94)), 0u);
    now_ms = 1500;
    CHECK_EQ(call_method(buf, DSCB_GetCurrentPosition, {sc(0x94), sc(0x98)}), 0u);
    CHECK_EQ(rd32(sc(0x94)), 0u);

    // Start(DSCBSTART_LOOPING): capturing and looping; 100 ms is 4410 bytes.
    CHECK_EQ(call_method(buf, DSCB_Start, {1}), 0u);
    CHECK_EQ(call_method(buf, DSCB_GetStatus, {sc(0x90)}), 0u);
    CHECK_EQ(rd32(sc(0x90)), 3u); // DSCBSTATUS_CAPTURING | DSCBSTATUS_LOOPING
    now_ms = 1600;
    CHECK_EQ(call_method(buf, DSCB_GetCurrentPosition, {sc(0x94), sc(0x98)}), 0u);
    CHECK_EQ(rd32(sc(0x94)), 4410u);
    CHECK_EQ(rd32(sc(0x98)), 4410u);
    // Either pointer may be NULL.
    CHECK_EQ(call_method(buf, DSCB_GetCurrentPosition, {0, sc(0x98)}), 0u);
    CHECK_EQ(call_method(buf, DSCB_GetCurrentPosition, {0, 0}), 0u);
    // Odd elapsed time: whole blocks only.
    now_ms = 1601;
    call_method(buf, DSCB_GetCurrentPosition, {sc(0x94), 0});
    CHECK_EQ(rd32(sc(0x94)) % 2, 0u);
    // Past the end it wraps: 1.1 s is 48510 bytes, 4410 into the ring.
    now_ms = 2600;
    call_method(buf, DSCB_GetCurrentPosition, {sc(0x94), 0});
    CHECK_EQ(rd32(sc(0x94)), 4410u);

    // Lock what was "captured": the guest's own garbage is replaced by silence.
    // A range that runs past the end comes back in two parts.
    uint32_t base_ptr = 0;
    {
        CHECK_EQ(call_method(buf, DSCB_Lock, {0, 16, sc(0xa0), sc(0xa4), sc(0xa8), sc(0xac), 0}),
                 0u);
        base_ptr = rd32(sc(0xa0));
        CHECK(base_ptr != 0);
        CHECK_EQ(rd32(sc(0xa4)), 16u);
        CHECK_EQ(rd32(sc(0xa8)), 0u);
        CHECK_EQ(rd32(sc(0xac)), 0u);
        CHECK_EQ(call_method(buf, DSCB_Unlock, {base_ptr, 16, 0, 0}), 0u);
    }
    if (base_ptr) {
        for (uint32_t i = 0; i < 44100; ++i)
            wr8(base_ptr + i, 0x5a);
        CHECK_EQ(
            call_method(buf, DSCB_Lock, {44000, 200, sc(0xa0), sc(0xa4), sc(0xa8), sc(0xac), 0}),
            0u);
        CHECK_EQ(rd32(sc(0xa0)), base_ptr + 44000);
        CHECK_EQ(rd32(sc(0xa4)), 100u);
        CHECK_EQ(rd32(sc(0xa8)), base_ptr);
        CHECK_EQ(rd32(sc(0xac)), 100u);
        bool silent = true;
        for (uint32_t i = 0; i < 100; ++i)
            silent &= rd8(base_ptr + 44000 + i) == 0 && rd8(base_ptr + i) == 0;
        CHECK(silent);
        CHECK_EQ(rd8(base_ptr + 100), 0x5au); // outside the lock: untouched
        CHECK_EQ(call_method(buf, DSCB_Unlock, {base_ptr + 44000, 100, base_ptr, 100}), 0u);
        // DSCBLOCK_ENTIREBUFFER ignores the length.
        CHECK_EQ(call_method(buf, DSCB_Lock, {0, 0, sc(0xa0), sc(0xa4), sc(0xa8), sc(0xac), 1}),
                 0u);
        CHECK_EQ(rd32(sc(0xa4)), 44100u);
        CHECK_EQ(call_method(buf, DSCB_Unlock, {base_ptr, 44100, 0, 0}), 0u);
        // Out of range offsets and lengths are refused.
        CHECK_EQ(
            call_method(buf, DSCB_Lock, {44100, 16, sc(0xa0), sc(0xa4), sc(0xa8), sc(0xac), 0}),
            DSERR_INVALIDPARAM_);
        CHECK_EQ(call_method(buf, DSCB_Lock, {0, 44101, sc(0xa0), sc(0xa4), sc(0xa8), sc(0xac), 0}),
                 DSERR_INVALIDPARAM_);
    }

    // Stop freezes the position; a later Start resumes from it.
    CHECK_EQ(call_method(buf, DSCB_Stop), 0u);
    now_ms = 5000;
    call_method(buf, DSCB_GetCurrentPosition, {sc(0x94), 0});
    CHECK_EQ(rd32(sc(0x94)), 4410u);
    call_method(buf, DSCB_GetStatus, {sc(0x90)});
    CHECK_EQ(rd32(sc(0x90)), 0u);
    // Start without looping stops at the end of the buffer.
    CHECK_EQ(call_method(buf, DSCB_Start, {0}), 0u);
    call_method(buf, DSCB_GetStatus, {sc(0x90)});
    CHECK_EQ(rd32(sc(0x90)), 1u);
    now_ms = 7000;
    call_method(buf, DSCB_GetStatus, {sc(0x90)});
    CHECK_EQ(rd32(sc(0x90)), 0u);

    CHECK_EQ(call_method(buf, RELEASE), 0u);
    CHECK_EQ(call_method(dsc, RELEASE), 0u);

    // 8-bit silence is 0x80.
    wr32(sc(0), 0);
    call_shim(create, {0, sc(0), 0});
    dsc = rd32(sc(0));
    put_wfx(wfx, 1, 2, 11025, 8);
    put_desc(desc, 0x1c, 4096, wfx);
    CHECK_EQ(call_method(dsc, DSC_CreateCaptureBuffer, {desc, sc(8), 0}), 0u);
    buf = rd32(sc(8));
    if (buf) {
        CHECK_EQ(call_method(buf, DSCB_Lock, {0, 8, sc(0xa0), sc(0xa4), sc(0xa8), sc(0xac), 0}),
                 0u);
        CHECK_EQ(rd8(rd32(sc(0xa0))), 0x80u);
        CHECK_EQ(rd8(rd32(sc(0xa0)) + 7), 0x80u);
        call_method(buf, RELEASE);
    }
    call_method(dsc, RELEASE);
    dsound_capture_enable_for_test(-1);
}

int main() {
    mem_init();
    imports_init();
    win32_init(".");
    dx_register_shims();
    dx_reset();
    g_stack_top = STACK_TOP - 4096;
    cpu_reset();
    host_set_time_source(clock_ms);
    g_scratch = heap_alloc(0x1000, true);
    test_no_capture_device();
    test_silent_capture_device();
    std::printf("dsound_capture_tests: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
