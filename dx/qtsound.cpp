// QuickTime for Windows' Sound Manager, through the host's audio.
//
// Director MX 2004's QT6Asset.x32 offers a sound engine of its own, "QT3Mix",
// and a movie that sets `the soundDevice = "QT3Mix"` (Physicus does) plays
// every sound through QuickTime's Sound Manager: SndNewChannel, then
// bufferCmd after bufferCmd with a callBackCmd behind each, which is how the
// client learns a buffer has played and hands over the next. The calls reach
// QuickTime.qts's dispatcher with selectors 0x0025xxxx (runtime/quicktime.cpp
// passes them here).
//
// A channel is one host audio stream. A bufferCmd's samples are converted to
// 16-bit little-endian PCM and queued behind what is playing; a callBackCmd
// marks the byte position it stands at and runs the channel's callback once
// the host has played that far. Callbacks run from the frame pump, on the guest
// thread, never inside a Sound Manager call.
#include "dx.h"
#include "host_api.h"
#include "../runtime/imports.h"
#include "../runtime/memory.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

namespace {
enum : uint32_t {
    SND_DO_COMMAND = 0x00250004,      // (SndChannelPtr, const SndCommand *, Boolean noWait)
    SND_DO_IMMEDIATE = 0x00250005,    // (SndChannelPtr, const SndCommand *)
    SND_NEW_CHANNEL = 0x00250006,     // (SndChannelPtr *, short synth, long init, userRoutine)
    SND_DISPOSE_CHANNEL = 0x00250007, // (SndChannelPtr, Boolean quietNow)
    SND_CHANNEL_STATUS = 0x0025000f,  // (SndChannelPtr, short length, SCStatus *)
    GET_DEFAULT_OUTPUT_VOLUME = 0x0025001b, // (long *)
    SET_DEFAULT_OUTPUT_VOLUME = 0x0025001c, // (long)
};
// Sound commands (SndCommand.cmd, its high bit the "data offset" flag).
enum : uint16_t {
    NULL_CMD = 0,
    QUIET_CMD = 3,
    FLUSH_CMD = 4,
    CALLBACK_CMD = 13,
    VOLUME_CMD = 46,
    SOUND_CMD = 80,
    BUFFER_CMD = 81,
};
constexpr uint32_t BAD_CHANNEL = uint32_t(-205); // badChannel
constexpr uint32_t BAD_FORMAT = uint32_t(-206);  // badFormat
constexpr uint32_t CHANNEL_BYTES = 0x40;         // SndChannel record: the guest's handle

struct Callback {
    uint64_t at; // byte position in the stream it stands behind
    uint16_t param1;
    uint32_t param2;
};
struct Channel {
    int channel = -1;
    uint32_t proc = 0;    // SndCallBackProcPtr(chan, SndCommand *), cdecl
    uint32_t command = 0; // guest SndCommand a callback is handed
    int rate = 0, channels = 0;
    bool started = false;
    uint64_t queued = 0; // bytes handed to the host since the stream began
    uint64_t base = 0;   // played bytes when the current stream began
    uint32_t volume = 0x01000100;
    std::deque<Callback> callbacks;
};
std::map<uint32_t, Channel> &channels() {
    static std::map<uint32_t, Channel> m;
    return m;
}
uint32_t g_default_volume = 0x01000100;

int32_t gain(uint32_t volume) {
    const double v = std::max(volume & 0xffff, volume >> 16) / 256.0;
    return v <= 0 ? -10000 : std::min(0, int32_t(std::lround(2000 * std::log10(v))));
}
uint64_t played(Channel &ch) {
    return ch.started ? ch.base + host_audio_played_bytes(ch.channel) : ch.queued;
}

uint32_t be32(uint32_t a) {
    return uint32_t(rd8(a)) << 24 | uint32_t(rd8(a + 1)) << 16 | uint32_t(rd8(a + 2)) << 8 |
           rd8(a + 3);
}
// A SoundHeader, ExtSoundHeader or CmpSoundHeader (by its encode byte) as
// interleaved 16-bit little-endian PCM. The header's own fields are the Mac's,
// big-endian where they are integers QuickTime reads as such, but on Windows
// the samples an extended header points at are the machine's: 16-bit
// little-endian. Director's QT3Mix hands over its mix that way (read as
// big-endian, every sample of it crackled). Only a compressed header names
// an order: 'twos' big-endian, 'sowt' little. 8-bit samples are unsigned
// except 'twos'.
bool decode(uint32_t header, std::vector<uint8_t> &pcm, int &rate, int &nchannels) {
    if (!header || !gm_valid(header, 22))
        return false;
    const uint8_t encode = rd8(header + 20);
    uint32_t samples = rd32(header), frames = 0, bits = 8;
    nchannels = 1;
    rate = int(rd32(header + 8) >> 16);
    bool big = false, is_signed = false;
    if (encode == 0x00) { // stdSH: 8-bit unsigned mono, length in bytes
        frames = rd32(header + 4);
        if (!samples)
            samples = header + 22;
    } else if (encode == 0xff || encode == 0xfe) { // extSH, cmpSH
        if (!gm_valid(header, 64))
            return false;
        nchannels = int(rd32(header + 4));
        frames = rd32(header + 22);
        bits = encode == 0xff ? rd16(header + 48) : rd16(header + 62);
        if (encode == 0xfe) {
            const uint32_t format = be32(header + 40);
            if (format == 0x736f7774) // 'sowt'
                big = false;
            else if (format == 0x74776f73) { // 'twos'
                is_signed = true;
                big = true;
            } else if (format != 0x72617720 && format != 0x4e4f4e45 &&
                       format != 0) // 'raw ', 'NONE'
                return false;
            if (rd16(header + 56) != 0 && rd16(header + 56) != 0xffff) // compressed
                return false;
        }
        if (!samples)
            samples = header + 64;
    } else {
        return false;
    }
    if (nchannels < 1 || nchannels > 2 || (bits != 8 && bits != 16) || rate <= 0 || !frames)
        return false;
    const uint32_t bytes = frames * uint32_t(nchannels) * (bits / 8);
    if (!gm_valid(samples, bytes))
        return false;
    pcm.resize(size_t(frames) * nchannels * 2);
    for (uint32_t i = 0; i < frames * uint32_t(nchannels); ++i) {
        int16_t v;
        if (bits == 8) {
            const uint8_t b = rd8(samples + i);
            v = int16_t(is_signed ? int16_t(int8_t(b)) << 8 : (int16_t(b) - 128) << 8);
        } else {
            const uint32_t at = samples + 2 * i;
            v = int16_t(big ? (rd8(at) << 8 | rd8(at + 1)) : (rd8(at) | rd8(at + 1) << 8));
        }
        pcm[2 * i] = uint8_t(v);
        pcm[2 * i + 1] = uint8_t(uint16_t(v) >> 8);
    }
    return true;
}

void stop(Channel &ch) {
    if (ch.channel >= 0)
        host_audio_stop(ch.channel);
    ch.started = false;
    ch.queued = ch.base = 0;
}

// bufferCmd: the samples go behind whatever the stream still has to play.
uint32_t buffer(Channel &ch, uint32_t header) {
    std::vector<uint8_t> pcm;
    int rate = 0, nchannels = 0;
    if (!decode(header, pcm, rate, nchannels))
        return BAD_FORMAT;
    if (ch.started &&
        (rate != ch.rate || nchannels != ch.channels || !host_audio_is_playing(ch.channel))) {
        // A new format, or a stream that ran dry: start again from here.
        const uint64_t done = played(ch);
        stop(ch);
        ch.queued = ch.base = done;
    }
    if (!ch.started) {
        HostAudioPlay p{};
        p.channel = ch.channel;
        p.pcm = pcm.data();
        p.bytes = uint32_t(pcm.size());
        p.sample_rate = rate;
        p.channels = nchannels;
        p.bits = 16;
        p.volume = gain(ch.volume);
        host_audio_play(&p);
        if (host_audio_stream(ch.channel) < 0) {
            host_audio_stop(ch.channel);
            return BAD_CHANNEL;
        }
        ch.started = true;
        ch.rate = rate;
        ch.channels = nchannels;
        ch.base = ch.queued;
        ch.queued += pcm.size();
        return 0;
    }
    const int32_t taken = host_audio_queue(ch.channel, pcm.data(), uint32_t(pcm.size()));
    ch.queued += uint32_t(std::max(taken, 0));
    return 0;
}

uint32_t command(Channel &ch, uint32_t cmd_ptr) {
    if (!cmd_ptr || !gm_valid(cmd_ptr, 8))
        return uint32_t(-50); // paramErr
    const uint16_t cmd = rd16(cmd_ptr) & 0x7fff;
    const uint16_t param1 = rd16(cmd_ptr + 2);
    const uint32_t param2 = rd32(cmd_ptr + 4);
    switch (cmd) {
    case BUFFER_CMD:
    case SOUND_CMD:
        return buffer(ch, param2);
    case CALLBACK_CMD:
        ch.callbacks.push_back({ch.queued, param1, param2});
        return 0;
    case QUIET_CMD:
        stop(ch);
        return 0;
    case FLUSH_CMD:
        stop(ch);
        ch.callbacks.clear();
        return 0;
    case VOLUME_CMD:
        ch.volume = param2;
        if (ch.started)
            host_audio_set_volume(ch.channel, gain(param2));
        return 0;
    default:
        return 0; // nullCmd and the rest change nothing here
    }
}

bool sound_manager(X86 *c, uint32_t selector) {
    auto &all = channels();
    switch (selector) {
    case SND_NEW_CHANNEL: {
        const uint32_t out = arg(c, 0);
        if (!out || !gm_valid(out, 4)) {
            set_eax(c, uint32_t(-50));
            return true;
        }
        uint32_t chan = rd32(out);
        if (!chan)
            chan = heap_alloc(CHANNEL_BYTES, true);
        const int32_t host = dx_alloc_audio_channel();
        const uint32_t cmd = heap_alloc(8, true);
        if (!chan || host < 0 || !cmd) {
            set_eax(c, uint32_t(-108)); // memFullErr
            return true;
        }
        Channel ch;
        ch.channel = host;
        ch.proc = arg(c, 3);
        ch.command = cmd;
        ch.volume = g_default_volume;
        all[chan] = ch;
        wr32(out, chan);
        set_eax(c, 0);
        return true;
    }
    case SND_DISPOSE_CHANNEL: {
        auto it = all.find(arg(c, 0));
        if (it == all.end()) {
            set_eax(c, BAD_CHANNEL);
            return true;
        }
        stop(it->second);
        dx_free_audio_channel(it->second.channel);
        heap_free(it->second.command);
        all.erase(it);
        set_eax(c, 0);
        return true;
    }
    case SND_DO_COMMAND:
    case SND_DO_IMMEDIATE: {
        auto it = all.find(arg(c, 0));
        set_eax(c, it == all.end() ? BAD_CHANNEL : command(it->second, arg(c, 1)));
        return true;
    }
    case SND_CHANNEL_STATUS: {
        auto it = all.find(arg(c, 0));
        const uint32_t out = arg(c, 2), length = arg(c, 1) & 0xffff;
        if (it == all.end() || !out || length < 24 || !gm_valid(out, 24)) {
            set_eax(c, it == all.end() ? BAD_CHANNEL : uint32_t(-50));
            return true;
        }
        Channel &ch = it->second;
        memset(g_mem + out, 0, 24);
        wr8(out + 12, ch.started && played(ch) < ch.queued); // scChannelBusy
        set_eax(c, 0);
        return true;
    }
    case GET_DEFAULT_OUTPUT_VOLUME:
        if (arg(c, 0) && gm_valid(arg(c, 0), 4))
            wr32(arg(c, 0), g_default_volume);
        set_eax(c, 0);
        return true;
    case SET_DEFAULT_OUTPUT_VOLUME:
        g_default_volume = arg(c, 0);
        set_eax(c, 0);
        return true;
    default:
        return false;
    }
}
} // namespace

void qtsound_register() {
    quicktime_set_sound_handler(sound_manager);
}

// Runs the callbacks whose place in the stream the host has played past.
void qtsound_frame_pump(X86 *c) {
    if (!c)
        return;
    std::vector<uint32_t> ids;
    for (auto &pair : channels())
        ids.push_back(pair.first);
    for (uint32_t id : ids) {
        for (;;) {
            auto it = channels().find(id); // a callback may dispose the channel
            if (it == channels().end() || it->second.callbacks.empty())
                break;
            Channel &ch = it->second;
            const Callback next = ch.callbacks.front();
            if (played(ch) < next.at)
                break;
            ch.callbacks.pop_front();
            if (!ch.proc)
                continue;
            wr16(ch.command, CALLBACK_CMD);
            wr16(ch.command + 2, next.param1);
            wr32(ch.command + 4, next.param2);
            const uint32_t args[2] = {id, ch.command};
            guest_call(c, ch.proc, args, 2);
        }
    }
}

void qtsound_shutdown() {
    for (auto &pair : channels()) {
        stop(pair.second);
        dx_free_audio_channel(pair.second.channel);
    }
    channels().clear();
}
