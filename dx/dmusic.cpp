// dmusic.cpp - DirectMusic (DirectX 6/7), present and silent.
//
// A game that plays its music through DirectMusic creates the DirectMusic
// object, a port, a performance and a loader, and only then decides whether
// it has music at all: LEGO Island 2 calls its performance unguarded once the
// objects exist, so a missing CLSID is a crash, not silence. These objects
// accept every call a game makes while setting up and playing, and the loader
// finds no files, so every segment, style and collection fails to load the way
// a missing file does and the game carries on without music. Nothing here
// synthesises: segments built from styles and DLS collections would need a
// DirectMusic composition engine.
//
// One object kind (K_DMUSIC) serves the DirectMusic object, its ports, the
// performance, the loader and the composer; each is reached through its own
// interface and vtable. Global performance parameters are kept so a game that
// reads back the master volume it set gets that value.
#include "com.h"
#include "dx.h"
#include "../runtime/memory.h"

#include <string.h>
#include <iterator>
#include <map>
#include <string>
#include <vector>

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

namespace {

const uint8_t CLSID_DirectMusic_[16] =
    IID_BYTES(0x636b9f10, 0x0c7d, 0x11d1, 0x95, 0xb2, 0x00, 0x20, 0xaf, 0xdc, 0x74, 0x21);
const uint8_t CLSID_DirectMusicPerformance_[16] =
    IID_BYTES(0xd2ac2881, 0xb39b, 0x11d1, 0x87, 0x04, 0x00, 0x60, 0x08, 0x93, 0xb1, 0xbd);
const uint8_t CLSID_DirectMusicLoader_[16] =
    IID_BYTES(0xd2ac2892, 0xb39b, 0x11d1, 0x87, 0x04, 0x00, 0x60, 0x08, 0x93, 0xb1, 0xbd);
const uint8_t CLSID_DirectMusicComposer_[16] =
    IID_BYTES(0xd2ac2890, 0xb39b, 0x11d1, 0x87, 0x04, 0x00, 0x60, 0x08, 0x93, 0xb1, 0xbd);

const uint8_t IID_IDirectMusic_[16] =
    IID_BYTES(0x6536115a, 0x7b2d, 0x11d2, 0xba, 0x18, 0x00, 0x00, 0xf8, 0x75, 0xac, 0x12);
const uint8_t IID_IDirectMusicPort_[16] =
    IID_BYTES(0x08f2d8c9, 0x37c2, 0x11d2, 0xb9, 0xf9, 0x00, 0x00, 0xf8, 0x75, 0xac, 0x12);
const uint8_t IID_IDirectMusicPerformance_[16] =
    IID_BYTES(0x07d43d03, 0x6523, 0x11d2, 0x87, 0x1d, 0x00, 0x60, 0x08, 0x93, 0xb1, 0xbd);
const uint8_t IID_IDirectMusicLoader_[16] =
    IID_BYTES(0x2ffaaca2, 0x5dca, 0x11d2, 0xaf, 0xa6, 0x00, 0xaa, 0x00, 0x24, 0xd8, 0xb6);
const uint8_t IID_IDirectMusicComposer_[16] =
    IID_BYTES(0xd2ac28bf, 0xb39b, 0x11d1, 0x87, 0x04, 0x00, 0x60, 0x08, 0x93, 0xb1, 0xbd);

const uint32_t S_FALSE_ = 1;
const uint32_t E_FAIL_ = 0x80004005u;
const uint32_t E_NOTIMPL_ = 0x80004001u;
const uint32_t E_POINTER_ = 0x80004003u;
const uint32_t DMUS_E_NOT_FOUND = 0x88781193u;
const uint32_t DMUS_E_LOADER_FAILEDOPEN = 0x88782002u;

// Each object's global parameters (performance) by GUID.
std::map<uint32_t, std::map<std::string, std::vector<uint8_t>>> &global_params() {
    static auto *m = new std::map<uint32_t, std::map<std::string, std::vector<uint8_t>>>();
    return *m;
}

void zero_out(uint32_t p, uint32_t bytes) {
    if (p && gm_valid(p, bytes))
        gm_zero(p, bytes);
}
// A new DirectMusic object seen through `iface`, written to the guest's
// out-pointer.
uint32_t new_view(ComIface iface, uint32_t out) {
    ComObj *o = com_new(K_DMUSIC);
    uint32_t v = o ? com_view(o, iface) : 0;
    if (!v) {
        if (o)
            com_release(o);
        return 0;
    }
    if (out && gm_valid(out, 4))
        wr32(out, v);
    return v;
}

#define DM_OK(name)                                                                                \
    void name(X86 *c) {                                                                            \
        com_ret(c, S_OK);                                                                          \
    }
#define DM_RET(name, hr)                                                                           \
    void name(X86 *c) {                                                                            \
        com_ret(c, hr);                                                                            \
    }
// A method whose argument `i` is an interface out-pointer it cannot fill.
#define DM_NOOBJ(name, i, hr)                                                                      \
    void name(X86 *c) {                                                                            \
        zero_out(arg(c, i), 4);                                                                    \
        com_ret(c, hr);                                                                            \
    }

// --- IDirectMusic: one synthesiser port, which plays nothing.
// DMUS_PORTCAPS (0x134 bytes): size, flags, guidPort, class, type, memory,
// channel groups, voices, audio channels, effects, description.
void write_port_caps(uint32_t caps) {
    if (!caps || !gm_valid(caps, 0x134))
        return;
    gm_zero(caps + 4, 0x130);
    wr32(caps + 0x04, 0x0000000bu); // DMUS_PC_DLS | DMUS_PC_SOFTWARESYNTH | DMUS_PC_DIRECTSOUND
    wr32(caps + 0x18, 1);           // DMUS_PC_OUTPUTCLASS
    wr32(caps + 0x1c, 3);           // DMUS_PORT_USER_MODE_SYNTH
    wr32(caps + 0x24, 1000);
    wr32(caps + 0x28, 128);
    wr32(caps + 0x2c, 2);
    gm_put_wstr(caps + 0x34, "Microsoft Synthesizer", 128);
}
void DM_EnumPort(X86 *c) {
    if (arg(c, 1) != 0) {
        com_ret(c, S_FALSE_);
        return;
    }
    write_port_caps(arg(c, 2));
    com_ret(c, S_OK);
}
DM_NOOBJ(DM_CreateMusicBuffer, 2, E_NOTIMPL_)
void DM_CreatePort(X86 *c) {
    uint32_t out = arg(c, 3);
    if (!out || !gm_valid(out, 4)) {
        com_ret(c, E_POINTER_);
        return;
    }
    com_ret(c, new_view(IF_DMPORT, out) ? S_OK : E_OUTOFMEMORY);
}
DM_RET(DM_EnumMasterClock, S_FALSE_)
DM_NOOBJ(DM_GetMasterClock, 2, E_NOTIMPL_)
DM_OK(DM_SetMasterClock)
DM_OK(DM_Activate)
void DM_GetDefaultPort(X86 *c) {
    zero_out(arg(c, 1), 16);
    com_ret(c, S_OK);
}
DM_OK(DM_SetDirectSound)
const ComMethod g_dmusic[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"EnumPort", 3, DM_EnumPort},
    {"CreateMusicBuffer", 4, DM_CreateMusicBuffer},
    {"CreatePort", 5, DM_CreatePort},
    {"EnumMasterClock", 3, DM_EnumMasterClock},
    {"GetMasterClock", 3, DM_GetMasterClock},
    {"SetMasterClock", 2, DM_SetMasterClock},
    {"Activate", 2, DM_Activate},
    {"GetDefaultPort", 2, DM_GetDefaultPort},
    {"SetDirectSound", 3, DM_SetDirectSound},
};

// --- IDirectMusicPort
DM_OK(PT_PlayBuffer)
DM_OK(PT_SetReadNotificationHandle)
DM_RET(PT_Read, S_FALSE_)
DM_NOOBJ(PT_DownloadInstrument, 2, E_FAIL_)
DM_OK(PT_UnloadInstrument)
DM_NOOBJ(PT_GetLatencyClock, 1, E_NOTIMPL_)
DM_RET(PT_GetRunningStats, E_NOTIMPL_)
DM_OK(PT_Compact)
void PT_GetCaps(X86 *c) {
    write_port_caps(arg(c, 1));
    com_ret(c, S_OK);
}
DM_RET(PT_DeviceIoControl, E_NOTIMPL_)
DM_OK(PT_SetNumChannelGroups)
void PT_GetNumChannelGroups(X86 *c) {
    if (arg(c, 1) && gm_valid(arg(c, 1), 4))
        wr32(arg(c, 1), 1);
    com_ret(c, S_OK);
}
DM_OK(PT_Activate)
DM_OK(PT_SetChannelPriority)
void PT_GetChannelPriority(X86 *c) {
    zero_out(arg(c, 3), 4);
    com_ret(c, S_OK);
}
DM_OK(PT_SetDirectSound)
DM_RET(PT_GetFormat, E_NOTIMPL_)
const ComMethod g_dmport[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"PlayBuffer", 2, PT_PlayBuffer},
    {"SetReadNotificationHandle", 2, PT_SetReadNotificationHandle},
    {"Read", 2, PT_Read},
    {"DownloadInstrument", 5, PT_DownloadInstrument},
    {"UnloadInstrument", 2, PT_UnloadInstrument},
    {"GetLatencyClock", 2, PT_GetLatencyClock},
    {"GetRunningStats", 2, PT_GetRunningStats},
    {"Compact", 1, PT_Compact},
    {"GetCaps", 2, PT_GetCaps},
    {"DeviceIoControl", 8, PT_DeviceIoControl},
    {"SetNumChannelGroups", 2, PT_SetNumChannelGroups},
    {"GetNumChannelGroups", 2, PT_GetNumChannelGroups},
    {"Activate", 2, PT_Activate},
    {"SetChannelPriority", 4, PT_SetChannelPriority},
    {"GetChannelPriority", 4, PT_GetChannelPriority},
    {"SetDirectSound", 3, PT_SetDirectSound},
    {"GetFormat", 4, PT_GetFormat},
};

// --- IDirectMusicPerformance: time stands still at zero and nothing plays.
void PF_Init(X86 *c) {
    // Init(ppDirectMusic, pDirectSound, hWnd): a null *ppDirectMusic asks the
    // performance to make the DirectMusic object and hand it back.
    uint32_t pp = arg(c, 1);
    if (pp && gm_valid(pp, 4) && !rd32(pp))
        new_view(IF_DMUSIC, pp);
    com_ret(c, S_OK);
}
void PF_PlaySegment(X86 *c) {
    zero_out(arg(c, 5), 4); // ppSegmentState, after a 64-bit start time
    com_ret(c, S_OK);
}
DM_OK(PF_Stop)
DM_NOOBJ(PF_GetSegmentState, 1, DMUS_E_NOT_FOUND)
DM_OK(PF_SetPrepareTime)
void PF_GetPrepareTime(X86 *c) {
    if (arg(c, 1) && gm_valid(arg(c, 1), 4))
        wr32(arg(c, 1), 1000);
    com_ret(c, S_OK);
}
DM_OK(PF_SetBumperLength)
void PF_GetBumperLength(X86 *c) {
    if (arg(c, 1) && gm_valid(arg(c, 1), 4))
        wr32(arg(c, 1), 50);
    com_ret(c, S_OK);
}
DM_OK(PF_SendPMsg)
void PF_MusicToReferenceTime(X86 *c) {
    zero_out(arg(c, 2), 8);
    com_ret(c, S_OK);
}
void PF_ReferenceToMusicTime(X86 *c) {
    zero_out(arg(c, 3), 4); // after a 64-bit reference time
    com_ret(c, S_OK);
}
DM_RET(PF_IsPlaying, S_FALSE_)
void PF_GetTime(X86 *c) {
    zero_out(arg(c, 1), 8);
    zero_out(arg(c, 2), 4);
    com_ret(c, S_OK);
}
DM_NOOBJ(PF_AllocPMsg, 2, E_OUTOFMEMORY)
DM_OK(PF_FreePMsg)
DM_NOOBJ(PF_GetGraph, 1, DMUS_E_NOT_FOUND)
DM_OK(PF_SetGraph)
DM_OK(PF_SetNotificationHandle)
DM_NOOBJ(PF_GetNotificationPMsg, 1, S_FALSE_)
DM_OK(PF_AddNotificationType)
DM_OK(PF_RemoveNotificationType)
DM_OK(PF_AddPort)
DM_OK(PF_RemovePort)
DM_OK(PF_AssignPChannelBlock)
DM_OK(PF_AssignPChannel)
DM_NOOBJ(PF_PChannelInfo, 2, E_FAIL_)
DM_NOOBJ(PF_DownloadInstrument, 3, E_FAIL_)
DM_OK(PF_Invalidate)
DM_RET(PF_GetParam, DMUS_E_NOT_FOUND)
DM_OK(PF_SetParam)
std::string guid_key(uint32_t g) {
    return g && gm_valid(g, 16) ? std::string((const char *)gm_ptr(g), 16) : std::string();
}
void PF_GetGlobalParam(X86 *c) {
    ComObj *o = com_this_arg(c);
    uint32_t p = arg(c, 2), size = arg(c, 3);
    if (!o || !p || !size || size > 4096 || !gm_valid(p, size)) {
        com_ret(c, E_POINTER_);
        return;
    }
    auto &params = global_params()[o->id];
    auto it = params.find(guid_key(arg(c, 1)));
    gm_zero(p, size);
    if (it == params.end()) {
        com_ret(c, DMUS_E_NOT_FOUND);
        return;
    }
    memcpy(gm_ptr(p), it->second.data(), std::min<size_t>(size, it->second.size()));
    com_ret(c, S_OK);
}
void PF_SetGlobalParam(X86 *c) {
    ComObj *o = com_this_arg(c);
    uint32_t p = arg(c, 2), size = arg(c, 3);
    if (!o || !p || !size || size > 4096 || !gm_valid(p, size)) {
        com_ret(c, E_POINTER_);
        return;
    }
    global_params()[o->id][guid_key(arg(c, 1))].assign(gm_ptr(p), gm_ptr(p) + size);
    com_ret(c, S_OK);
}
void PF_GetLatencyTime(X86 *c) {
    zero_out(arg(c, 1), 8);
    com_ret(c, S_OK);
}
void PF_GetQueueTime(X86 *c) {
    zero_out(arg(c, 1), 8);
    com_ret(c, S_OK);
}
DM_OK(PF_AdjustTime)
DM_OK(PF_CloseDown)
void PF_GetResolvedTime(X86 *c) {
    // GetResolvedTime(rtTime (64-bit), prtResolved, dwFlags): now is the time.
    uint32_t out = arg(c, 3);
    if (out && gm_valid(out, 8)) {
        wr32(out, arg(c, 1));
        wr32(out + 4, arg(c, 2));
    }
    com_ret(c, S_OK);
}
DM_RET(PF_MIDIToMusic, E_FAIL_)
DM_RET(PF_MusicToMIDI, E_FAIL_)
DM_RET(PF_TimeToRhythm, E_FAIL_)
DM_RET(PF_RhythmToTime, E_FAIL_)
const ComMethod g_dmperf[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"Init", 4, PF_Init},
    {"PlaySegment", 6, PF_PlaySegment},
    {"Stop", 5, PF_Stop},
    {"GetSegmentState", 3, PF_GetSegmentState},
    {"SetPrepareTime", 2, PF_SetPrepareTime},
    {"GetPrepareTime", 2, PF_GetPrepareTime},
    {"SetBumperLength", 2, PF_SetBumperLength},
    {"GetBumperLength", 2, PF_GetBumperLength},
    {"SendPMsg", 2, PF_SendPMsg},
    {"MusicToReferenceTime", 3, PF_MusicToReferenceTime},
    {"ReferenceToMusicTime", 4, PF_ReferenceToMusicTime},
    {"IsPlaying", 3, PF_IsPlaying},
    {"GetTime", 3, PF_GetTime},
    {"AllocPMsg", 3, PF_AllocPMsg},
    {"FreePMsg", 2, PF_FreePMsg},
    {"GetGraph", 2, PF_GetGraph},
    {"SetGraph", 2, PF_SetGraph},
    {"SetNotificationHandle", 4, PF_SetNotificationHandle},
    {"GetNotificationPMsg", 2, PF_GetNotificationPMsg},
    {"AddNotificationType", 2, PF_AddNotificationType},
    {"RemoveNotificationType", 2, PF_RemoveNotificationType},
    {"AddPort", 2, PF_AddPort},
    {"RemovePort", 2, PF_RemovePort},
    {"AssignPChannelBlock", 4, PF_AssignPChannelBlock},
    {"AssignPChannel", 5, PF_AssignPChannel},
    {"PChannelInfo", 5, PF_PChannelInfo},
    {"DownloadInstrument", 9, PF_DownloadInstrument},
    {"Invalidate", 3, PF_Invalidate},
    {"GetParam", 7, PF_GetParam},
    {"SetParam", 6, PF_SetParam},
    {"GetGlobalParam", 4, PF_GetGlobalParam},
    {"SetGlobalParam", 4, PF_SetGlobalParam},
    {"GetLatencyTime", 2, PF_GetLatencyTime},
    {"GetQueueTime", 2, PF_GetQueueTime},
    {"AdjustTime", 3, PF_AdjustTime},
    {"CloseDown", 1, PF_CloseDown},
    {"GetResolvedTime", 5, PF_GetResolvedTime},
    {"MIDIToMusic", 6, PF_MIDIToMusic},
    {"MusicToMIDI", 6, PF_MusicToMIDI},
    {"TimeToRhythm", 7, PF_TimeToRhythm},
    {"RhythmToTime", 7, PF_RhythmToTime},
};

// --- IDirectMusicLoader: no file is found, so each load fails as an
// unreadable file does and the game goes on without that piece of music.
void LD_GetObject(X86 *c) {
    zero_out(arg(c, 3), 4);
    log_once("dmusic.load", "dmusic: DirectMusic content is not played; loads report it missing");
    com_ret(c, DMUS_E_LOADER_FAILEDOPEN);
}
DM_OK(LD_SetObject)
DM_OK(LD_SetSearchDirectory)
DM_OK(LD_ScanDirectory)
DM_OK(LD_CacheObject)
DM_OK(LD_ReleaseObject)
DM_OK(LD_ClearCache)
DM_OK(LD_EnableCache)
DM_RET(LD_EnumObject, S_FALSE_)
const ComMethod g_dmloader[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"GetObject", 4, LD_GetObject},
    {"SetObject", 2, LD_SetObject},
    {"SetSearchDirectory", 4, LD_SetSearchDirectory},
    {"ScanDirectory", 4, LD_ScanDirectory},
    {"CacheObject", 2, LD_CacheObject},
    {"ReleaseObject", 2, LD_ReleaseObject},
    {"ClearCache", 2, LD_ClearCache},
    {"EnableCache", 3, LD_EnableCache},
    {"EnumObject", 4, LD_EnumObject},
};

// --- IDirectMusicComposer: nothing to compose from.
DM_NOOBJ(CP_ComposeSegmentFromTemplate, 5, E_FAIL_)
DM_NOOBJ(CP_ComposeSegmentFromShape, 8, E_FAIL_)
DM_NOOBJ(CP_ComposeTransition, 7, E_FAIL_)
void CP_AutoTransition(X86 *c) {
    zero_out(arg(c, 6), 4);
    zero_out(arg(c, 7), 4);
    zero_out(arg(c, 8), 4);
    com_ret(c, E_FAIL_);
}
DM_NOOBJ(CP_ComposeTemplateFromShape, 6, E_FAIL_)
DM_RET(CP_ChangeChordMap, E_FAIL_)
const ComMethod g_dmcomposer[] = {
    {"QueryInterface", 3, com_QueryInterface},
    {"AddRef", 1, com_AddRef},
    {"Release", 1, com_Release},
    {"ComposeSegmentFromTemplate", 6, CP_ComposeSegmentFromTemplate},
    {"ComposeSegmentFromShape", 9, CP_ComposeSegmentFromShape},
    {"ComposeTransition", 8, CP_ComposeTransition},
    {"AutoTransition", 9, CP_AutoTransition},
    {"ComposeTemplateFromShape", 7, CP_ComposeTemplateFromShape},
    {"ChangeChordMap", 4, CP_ChangeChordMap},
};

ComObj *dmusic_create() {
    return com_new(K_DMUSIC);
}
void dmusic_destroy(ComObj *o) {
    global_params().erase(o->id);
}

} // namespace

void dmusic_register() {
    static bool done = false;
    if (done)
        return;
    done = true;
    com_define(IF_DMUSIC, "DMUSIC.dll", "IDirectMusic", g_dmusic, std::size(g_dmusic));
    com_define(IF_DMPORT, "DMUSIC.dll", "IDirectMusicPort", g_dmport, std::size(g_dmport));
    com_define(IF_DMPERF, "DMIME.dll", "IDirectMusicPerformance", g_dmperf, std::size(g_dmperf));
    com_define(IF_DMLOADER, "DMLOADER.dll", "IDirectMusicLoader", g_dmloader,
               std::size(g_dmloader));
    com_define(IF_DMCOMPOSER, "DMCOMPOS.dll", "IDirectMusicComposer", g_dmcomposer,
               std::size(g_dmcomposer));
    for (ComIface f : {IF_DMUSIC, IF_DMPORT, IF_DMPERF, IF_DMLOADER, IF_DMCOMPOSER})
        com_bind(f, K_DMUSIC);
    com_register_iid(IF_DMUSIC, IID_IDirectMusic_);
    com_register_iid(IF_DMPORT, IID_IDirectMusicPort_);
    com_register_iid(IF_DMPERF, IID_IDirectMusicPerformance_);
    com_register_iid(IF_DMLOADER, IID_IDirectMusicLoader_);
    com_register_iid(IF_DMCOMPOSER, IID_IDirectMusicComposer_);
    com_set_destructor(K_DMUSIC, dmusic_destroy);
    com_register_class(CLSID_DirectMusic_, "DirectMusic", IF_DMUSIC, dmusic_create);
    com_register_class(CLSID_DirectMusicPerformance_, "DirectMusicPerformance", IF_DMPERF,
                       dmusic_create);
    com_register_class(CLSID_DirectMusicLoader_, "DirectMusicLoader", IF_DMLOADER, dmusic_create);
    com_register_class(CLSID_DirectMusicComposer_, "DirectMusicComposer", IF_DMCOMPOSER,
                       dmusic_create);
}

void dmusic_reset() {
    global_params().clear();
}
