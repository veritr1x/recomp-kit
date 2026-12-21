// WinMM waveform output, also exported by multimedia redirection DLLs. A
// WAVEHDR stays in queue until its decoded PCM reaches the device clock.
#include "com.h"
#include "dx.h"
#include "host_api.h"
#include "../runtime/imports.h"
#include "../runtime/win32.h"
#include <cstdio>
#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <memory>
#include <vector>
#ifdef RECOMP_HAVE_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
}
#endif
namespace {
struct Buffer {
    uint32_t header;
    uint64_t start, end;
    std::vector<uint8_t> pcm;
};
struct Wave {
    int channel = -1, rate = 0, channels = 0, bits = 0, block = 0;
    uint16_t format = 0;
    uint32_t volume = 0xffffffff;
    bool paused = false, started = false;
    uint64_t completed = 0, epoch = 0, queued = 0, total = 0;
    std::deque<Buffer> buffers;
    // CALLBACK_FUNCTION: the guest routine and its instance word, and the
    // headers whose WOM_DONE it has yet to hear (see deliver).
    uint32_t callback = 0, instance = 0;
    std::deque<uint32_t> done;
    // A header written with WHDR_BEGINLOOP and WHDR_ENDLOOP both set and more
    // than one loop (a software mixer plays every sound this way, 0xffffffff for "until
    // reset"). It plays as a host loop whose samples are copied again from
    // guest memory at every pump, in case the guest rewrites them; `laps`
    // counts wraps of the host position so the reported position keeps growing
    // as Windows' does, and after dwLoops laps the header is done.
    uint32_t ring_header = 0, ring_ptr = 0, ring_size = 0, ring_last = 0, ring_loops = 0;
    uint64_t ring_laps = 0;
    // Once the host has made the ring a stream (host_audio_stream), its
    // position is where the stream began plus what it has played since.
    bool ring_streamed = false;
    uint32_t ring_base = 0;
    // What the host was last given, so a pump hands over only what changed.
    std::vector<uint8_t> ring_shadow;
#ifdef RECOMP_HAVE_FFMPEG
    AVCodecContext *decoder = nullptr;
    AVFrame *frame = nullptr;
    AVPacket *packet = nullptr;
#endif
    ~Wave() {
        if (channel >= 0) {
            host_audio_stop(channel);
            dx_free_audio_channel(channel);
        }
#ifdef RECOMP_HAVE_FFMPEG
        avcodec_free_context(&decoder);
        av_frame_free(&frame);
        av_packet_free(&packet);
#endif
    }
};
std::map<uint32_t, std::unique_ptr<Wave>> waves;
uint32_t next_wave = 0x57415601;
Wave *get(uint32_t id) {
    auto it = waves.find(id);
    return it == waves.end() ? nullptr : it->second.get();
}
int gain(const Wave &w) {
    double v = std::max(w.volume & 65535, w.volume >> 16) / 65535.0;
    return v > 0 ? int(std::lround(2000 * std::log10(v))) : -10000;
}
void collect(Wave &w) {
    if (w.started)
        w.completed = std::min(w.total, w.epoch + host_audio_played_bytes(w.channel));
    while (!w.buffers.empty() && w.buffers.front().end <= w.completed) {
        auto h = w.buffers.front().header;
        if (gm_valid(h, 32))
            wr32(h + 16, (rd32(h + 16) & ~0x10u) | 1);
        if (w.callback)
            w.done.push_back(h);
        w.buffers.pop_front();
    }
}
// A wave opened with CALLBACK_FUNCTION hears WOM_DONE for each finished header.
// Windows calls it from its own audio thread; here it runs on the guest thread
// that reaches a waveOut call or the frame pump, never inside another
// delivery, so a callback that writes the next buffer does not recurse.
constexpr uint32_t WOM_OPEN = 0x3bb, WOM_CLOSE = 0x3bc, WOM_DONE = 0x3bd;
bool delivering = false;
// waveOutProc(wave, message, instance, param1, param2), stdcall.
void wave_proc(X86 *c, uint32_t cb, uint32_t id, uint32_t message, uint32_t instance,
               uint32_t param1) {
    const uint32_t args[5] = {id, message, instance, param1, 0};
    guest_call(c, cb, args, 5);
}
void deliver(X86 *c, uint32_t id) {
    if (!c || delivering)
        return;
    delivering = true;
    for (;;) {
        auto *w = get(id); // the callback may close the wave
        if (!w || w->done.empty())
            break;
        uint32_t h = w->done.front(), cb = w->callback, instance = w->instance;
        w->done.pop_front();
        wave_proc(c, cb, id, WOM_DONE, instance, h);
    }
    delivering = false;
}
// Bytes a ring has played: the host's lap position plus the laps seen so far.
uint64_t ring_played(Wave &w) {
    if (w.ring_streamed)
        return uint64_t(w.ring_base) + host_audio_played_bytes(w.channel);
    uint32_t pos = host_audio_position(w.channel) % w.ring_size;
    if (pos < w.ring_last)
        ++w.ring_laps;
    w.ring_last = pos;
    return w.ring_laps * w.ring_size + pos;
}
void end_ring(Wave &w);
// Hands the host the runs of the ring the guest changed since the last pump,
// in 512-byte blocks: rewriting unchanged samples next to the play cursor is
// a join the host has to fade, and the guest only ever touches a chunk or two.
void ring_feed(Wave &w) {
    const uint8_t *now = g_mem + w.ring_ptr;
    constexpr uint32_t block = 512;
    uint32_t run = 0, n = 0;
    for (uint32_t at = 0; at <= w.ring_size; at += block) {
        uint32_t len = std::min(block, w.ring_size - std::min(at, w.ring_size));
        bool changed = len && memcmp(now + at, w.ring_shadow.data() + at, len) != 0;
        if (changed) {
            if (!n)
                run = at;
            n += len;
            continue;
        }
        if (n) {
            host_audio_write(w.channel, now + run, run, n);
            memcpy(w.ring_shadow.data() + run, now + run, n);
            n = 0;
        }
    }
    if (n) { // a changed run reaching a ring that is not a whole number of blocks
        host_audio_write(w.channel, now + run, run, n);
        memcpy(w.ring_shadow.data() + run, now + run, n);
    }
}
void pump(Wave &w) {
    if (w.ring_header) {
        // A paused ring is silent on the host: its position stays where the
        // pause left it until waveOutRestart plays it on from there.
        if (w.paused)
            return;
        w.completed = ring_played(w);
        const uint64_t end = uint64_t(w.ring_loops) * w.ring_size;
        if (w.ring_loops != 0xffffffffu && w.completed >= end) {
            w.completed = end;
            end_ring(w);
            return;
        }
        if (!w.paused && gm_valid(w.ring_ptr, w.ring_size))
            ring_feed(w);
        return;
    }
    collect(w);
    if (w.paused)
        return;
    uint32_t ahead = uint32_t(w.rate * w.channels * (w.bits / 8));
    for (auto &b : w.buffers) {
        if (w.queued >= b.end)
            continue;
        size_t offset = size_t(w.queued - b.start);
        uint32_t n = uint32_t(b.pcm.size() - offset);
        if (!w.started) {
            HostAudioPlay p{};
            p.channel = w.channel;
            p.pcm = b.pcm.data() + offset;
            p.bytes = n;
            p.sample_rate = w.rate;
            p.channels = w.channels;
            p.bits = w.bits;
            p.volume = gain(w);
            host_audio_play(&p);
            if (host_audio_stream(w.channel) < 0) {
                host_audio_stop(w.channel);
                return;
            }
            w.started = true;
            w.epoch = w.completed;
            w.queued += n;
        } else {
            if (host_audio_queued_bytes(w.channel) >= ahead)
                return;
            int taken = host_audio_queue(w.channel, b.pcm.data() + offset, n);
            if (taken <= 0)
                return;
            w.queued += uint32_t(taken);
            if (uint32_t(taken) < n)
                return;
        }
    }
}
// A ring's header is done: its laps are played, or the wave was reset.
void end_ring(Wave &w) {
    host_audio_stop(w.channel);
    if (gm_valid(w.ring_header, 32))
        wr32(w.ring_header + 16, (rd32(w.ring_header + 16) & ~0x10u) | 1);
    if (w.callback)
        w.done.push_back(w.ring_header);
    w.ring_header = w.ring_ptr = w.ring_size = w.ring_last = w.ring_loops = 0;
    w.ring_laps = 0;
    w.ring_streamed = false;
    w.ring_base = 0;
    w.ring_shadow.clear();
}
void reset(Wave &w) {
    host_audio_stop(w.channel);
    if (w.ring_header)
        end_ring(w);
    for (auto &b : w.buffers) {
        if (gm_valid(b.header, 32))
            wr32(b.header + 16, (rd32(b.header + 16) & ~0x10u) | 1);
        if (w.callback)
            w.done.push_back(b.header);
    }
    w.buffers.clear();
    w.started = false;
    w.paused = false;
    w.completed = w.epoch = w.queued = w.total = 0;
#ifdef RECOMP_HAVE_FFMPEG
    if (w.decoder)
        avcodec_flush_buffers(w.decoder);
#endif
}
bool decode(Wave &w, uint32_t ptr, uint32_t size, std::vector<uint8_t> &pcm) {
    if (w.format == 1) {
        pcm.assign(g_mem + ptr, g_mem + ptr + size);
        return true;
    }
#ifdef RECOMP_HAVE_FFMPEG
    if (!w.decoder || size % w.block)
        return false;
    for (uint32_t offset = 0; offset < size; offset += w.block) {
        av_packet_unref(w.packet);
        if (av_new_packet(w.packet, w.block) < 0)
            return false;
        memcpy(w.packet->data, g_mem + ptr + offset, w.block);
        if (avcodec_send_packet(w.decoder, w.packet) < 0)
            return false;
        while (avcodec_receive_frame(w.decoder, w.frame) >= 0) {
            auto &f = *w.frame;
            if (f.format != AV_SAMPLE_FMT_S16P && f.format != AV_SAMPLE_FMT_S16)
                return false;
            size_t old = pcm.size();
            pcm.resize(old + size_t(f.nb_samples) * w.channels * 2);
            for (int i = 0; i < f.nb_samples; ++i)
                for (int ch = 0; ch < w.channels; ++ch) {
                    const uint8_t *src = f.format == AV_SAMPLE_FMT_S16P
                                             ? f.extended_data[ch] + i * 2
                                             : f.extended_data[0] + (i * w.channels + ch) * 2;
                    memcpy(pcm.data() + old + (size_t(i) * w.channels + ch) * 2, src, 2);
                }
            av_frame_unref(w.frame);
        }
    }
    return true;
#else
    return false;
#endif
}
void open_wave(X86 *c) {
    set_eax(c, 32);
    uint32_t out = arg(c, 0), fmt = arg(c, 2), flags = arg(c, 5);
    if (out && gm_valid(out, 4))
        wr32(out, 0);
    if (!fmt || !gm_valid(fmt, 16))
        return;
    // Callback-free playback, CALLBACK_FUNCTION and WAVE_FORMAT_QUERY.
    // Unsupported callback modes must fail explicitly rather than claiming
    // completion events were sent.
    const uint32_t callback_kind = flags & 0x70000;
    if (callback_kind && callback_kind != 0x30000) {
        set_eax(c, 8);
        return;
    }
    auto w = std::make_unique<Wave>();
    w->format = rd16(fmt);
    w->channels = rd16(fmt + 2);
    w->rate = rd32(fmt + 4);
    w->bits = rd16(fmt + 14);
    w->block = rd16(fmt + 12);
    if (w->rate <= 0 || w->rate > 192000 || (w->channels != 1 && w->channels != 2) || !w->block)
        return;
    if (w->format == 1) {
        if ((w->bits != 8 && w->bits != 16) || w->block != w->channels * w->bits / 8)
            return;
    } else if (w->format == 0x11) {
#ifdef RECOMP_HAVE_FFMPEG
        if (!gm_valid(fmt, 20) || rd16(fmt + 16) < 2 || w->bits != 4)
            return;
        const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_ADPCM_IMA_WAV);
        if (!codec)
            return;
        w->decoder = avcodec_alloc_context3(codec);
        if (!w->decoder)
            return;
        w->decoder->sample_rate = w->rate;
        w->decoder->block_align = w->block;
        w->decoder->bits_per_coded_sample = 4;
        av_channel_layout_default(&w->decoder->ch_layout, w->channels);
        if (avcodec_open2(w->decoder, codec, nullptr) < 0)
            return;
        w->frame = av_frame_alloc();
        w->packet = av_packet_alloc();
        if (!w->frame || !w->packet)
            return;
        w->bits = 16;
#else
        return;
#endif
    } else
        return;
    if (flags & 1) {
        set_eax(c, 0);
        return;
    }
    if (!out || !gm_valid(out, 4)) {
        set_eax(c, 11);
        return;
    }
    w->channel = dx_alloc_audio_channel();
    if (w->channel < 0) {
        set_eax(c, 4);
        return;
    }
    if (callback_kind == 0x30000) {
        w->callback = arg(c, 3);
        w->instance = arg(c, 4);
    }
    uint32_t h = next_wave++;
    uint32_t cb = w->callback, instance = w->instance;
    waves[h] = std::move(w);
    wr32(out, h);
    if (cb)
        wave_proc(c, cb, h, WOM_OPEN, instance, 0);
    set_eax(c, 0);
    LOGV("waveOut: opened %08x format=%x", h, rd16(fmt));
}
void prepare(X86 *c) {
    auto w = get(arg(c, 0));
    uint32_t h = arg(c, 1);
    set_eax(c, 5);
    if (!w)
        return;
    if (arg(c, 2) < 32 || !h || !gm_valid(h, 32)) {
        set_eax(c, 11);
        return;
    }
    wr32(h + 16, rd32(h + 16) | 2);
    set_eax(c, 0);
}
void unprepare(X86 *c) {
    auto w = get(arg(c, 0));
    uint32_t h = arg(c, 1);
    set_eax(c, 5);
    if (!w)
        return;
    collect(*w);
    if (arg(c, 2) < 32 || !h || !gm_valid(h, 32)) {
        set_eax(c, 11);
        return;
    }
    if (rd32(h + 16) & 0x10) {
        set_eax(c, 33);
        return;
    }
    wr32(h + 16, rd32(h + 16) & ~2u);
    set_eax(c, 0);
}
void write_wave(X86 *c) {
    auto w = get(arg(c, 0));
    uint32_t h = arg(c, 1);
    set_eax(c, 5);
    if (!w)
        return;
    pump(*w);
    if (arg(c, 2) < 32 || !h || !gm_valid(h, 32)) {
        set_eax(c, 11);
        return;
    }
    uint32_t flags = rd32(h + 16), ptr = rd32(h), size = rd32(h + 4);
    if (!(flags & 2)) {
        set_eax(c, 34);
        return;
    }
    if (flags & 0x10) {
        set_eax(c, 33);
        return;
    }
    // Both loop flags on one header: dwLoops plays of it. Until reset
    // (0xffffffff) is a host loop; a count is one buffer holding that many
    // copies, so it ends on its last sample like any other.
    const uint32_t loops = (flags & 0xc) == 0xc ? rd32(h + 20) : 1;
    const bool ring = loops == 0xffffffffu;
    if (((flags & 0xc) && !ring && (flags & 0xc) != 0xc) || !ptr || size > 16 * 1024 * 1024 ||
        !gm_valid(ptr, size)) {
        set_eax(c, 11);
        return;
    }
    if (ring) {
        // One ring per wave, PCM only, and nothing else queued ahead of it.
        if (w->format != 1 || w->ring_header || !w->buffers.empty() || size < (uint32_t)w->block) {
            set_eax(c, 11);
            return;
        }
        w->ring_header = h;
        w->ring_ptr = ptr;
        w->ring_size = size - size % uint32_t(w->block);
        w->ring_last = 0;
        w->ring_laps = 0;
        w->ring_loops = rd32(h + 20);
        w->ring_shadow.assign(g_mem + ptr, g_mem + ptr + w->ring_size);
        w->completed = 0;
        HostAudioPlay p{};
        p.channel = w->channel;
        p.pcm = g_mem + ptr;
        p.bytes = w->ring_size;
        p.sample_rate = w->rate;
        p.channels = w->channels;
        p.bits = w->bits;
        p.loop = 1;
        p.volume = gain(*w);
        host_audio_play(&p);
        // A ring the guest rewrites is a stream to the host, as a DirectSound
        // one is: in-place writes land in what is sounding, and the position
        // keeps counting past the end of the buffer instead of stopping there.
        int32_t at = host_audio_stream(w->channel);
        w->ring_streamed = at >= 0;
        w->ring_base = at > 0 ? uint32_t(at) : 0;
        wr32(h + 16, (flags & ~1u) | 0x10);
        LOGV("waveOut: %08x loops %u bytes %u times", arg(c, 0), w->ring_size, w->ring_loops);
        set_eax(c, 0);
        return;
    }
    Buffer b{};
    b.header = h;
    b.start = w->total;
    if (!decode(*w, ptr, size, b.pcm)) {
        set_eax(c, 32);
        return;
    }
    if (loops > 1 && loops != 0xffffffffu) {
        const size_t one = b.pcm.size();
        if (one && one * loops <= 64u * 1024 * 1024) {
            b.pcm.resize(one * loops);
            for (uint32_t i = 1; i < loops; ++i)
                memcpy(b.pcm.data() + one * i, b.pcm.data(), one);
        }
    }
    b.end = b.start + b.pcm.size();
    w->total = b.end;
    w->buffers.push_back(std::move(b));
    wr32(h + 16, (flags & ~1u) | 0x10);
    pump(*w);
    deliver(c, arg(c, 0)); // a callback leaves its own EAX behind
    set_eax(c, 0);
}
void pause_wave(X86 *c) {
    auto w = get(arg(c, 0));
    set_eax(c, 5);
    if (!w)
        return;
    if (w->ring_header && !w->paused)
        w->completed = ring_played(*w);
    collect(*w);
    host_audio_stop(w->channel);
    w->started = false;
    w->paused = true;
    w->queued = w->completed;
    set_eax(c, 0);
}
void restart(X86 *c) {
    auto w = get(arg(c, 0));
    set_eax(c, 5);
    if (w) {
        if (w->paused && w->ring_header && w->ring_size && gm_valid(w->ring_ptr, w->ring_size)) {
            // The pause stopped the host's loop: start it again at the sample
            // the ring had reached, a stream counting on from that position.
            HostAudioPlay p{};
            p.channel = w->channel;
            p.pcm = g_mem + w->ring_ptr;
            p.bytes = w->ring_size;
            p.sample_rate = w->rate;
            p.channels = w->channels;
            p.bits = w->bits;
            p.loop = 1;
            p.volume = gain(*w);
            p.start_offset = uint32_t(w->completed % w->ring_size);
            host_audio_play(&p);
            w->ring_shadow.assign(g_mem + w->ring_ptr, g_mem + w->ring_ptr + w->ring_size);
            w->ring_streamed = host_audio_stream(w->channel) >= 0;
            w->ring_base = uint32_t(w->completed);
            w->ring_laps = w->completed / w->ring_size;
            w->ring_last = p.start_offset;
        }
        w->paused = false;
        pump(*w);
        set_eax(c, 0);
    }
}
void reset_wave(X86 *c) {
    auto w = get(arg(c, 0));
    set_eax(c, 5);
    if (w) {
        reset(*w);
        deliver(c, arg(c, 0)); // a callback leaves its own EAX behind
        set_eax(c, 0);
    }
}
void close_wave(X86 *c) {
    auto w = get(arg(c, 0));
    set_eax(c, 5);
    if (!w)
        return;
    collect(*w);
    if (!w->buffers.empty()) {
        set_eax(c, 33);
        return;
    }
    uint32_t cb = w->callback, instance = w->instance;
    waves.erase(arg(c, 0));
    if (cb)
        wave_proc(c, cb, arg(c, 0), WOM_CLOSE, instance, 0);
    set_eax(c, 0);
}
void position(X86 *c) {
    auto w = get(arg(c, 0));
    uint32_t p = arg(c, 1);
    set_eax(c, 5);
    if (!w)
        return;
    if (arg(c, 2) < 12 || !p || !gm_valid(p, 12)) {
        set_eax(c, 11);
        return;
    }
    pump(*w);
    uint64_t frames = w->completed / (w->channels * (w->bits / 8));
    uint32_t type = rd32(p);
    if (type == 2)
        wr32(p + 4, uint32_t(frames));
    else if (type == 4)
        wr32(p + 4, uint32_t(w->completed));
    else {
        wr32(p, 1);
        wr32(p + 4, uint32_t(frames * 1000 / w->rate));
    }
    set_eax(c, 0);
}
void set_volume(X86 *c) {
    auto w = get(arg(c, 0));
    set_eax(c, 5);
    if (w) {
        w->volume = arg(c, 1);
        host_audio_set_volume(w->channel, gain(*w));
        set_eax(c, 0);
    }
}
// waveOutGetVolume(wave, &volume): what SetVolume last set, full volume on a
// device (or wave) that was never set.
void get_volume(X86 *c) {
    auto w = get(arg(c, 0));
    uint32_t out = arg(c, 1);
    if (!out || !gm_valid(out, 4)) {
        set_eax(c, 11); // MMSYSERR_INVALPARAM
        return;
    }
    wr32(out, w ? w->volume : 0xffffffffu);
    set_eax(c, 0);
}
// waveOutGetDevCapsA(device, WAVEOUTCAPSA*, size): one stereo device that
// plays every standard PCM format and has a volume control.
void dev_caps_a(X86 *c) {
    uint32_t out = arg(c, 1), size = arg(c, 2);
    if (!out || size < 52 || !gm_valid(out, 52)) {
        set_eax(c, 11);
        return;
    }
    memset(g_mem + out, 0, 52);
    wr16(out, 1);         // wMid: Microsoft
    wr16(out + 2, 2);     // wPid: wave out
    wr32(out + 4, 0x400); // vDriverVersion
    gm_put_str(out + 8, "Wave Out", 32);
    wr32(out + 40, 0xfff); // dwFormats: 11.025 to 44.1 kHz, mono/stereo, 8/16-bit
    wr16(out + 44, 2);     // wChannels
    wr32(out + 48, 0x0c);  // dwSupport: WAVECAPS_VOLUME | WAVECAPS_LRVOLUME
    set_eax(c, 0);
}
// sndPlaySoundA(name, flags) and PlaySoundA(name, module, flags): one sound at
// a time on a channel of its own, from a .wav file (or one in memory with
// SND_MEMORY). Only PCM; a name the kit cannot read plays nothing. Play is
// always asynchronous, and SND_LOOP repeats until the next call.
int32_t g_sound_channel = -1;
std::vector<uint8_t> read_sound(uint32_t name, bool memory) {
    std::vector<uint8_t> bytes;
    if (memory) {
        if (gm_valid(name, 8) && !memcmp(g_mem + name, "RIFF", 4)) {
            uint32_t n = rd32(name + 4) + 8;
            if (gm_valid(name, n))
                bytes.assign(g_mem + name, g_mem + name + n);
        }
        return bytes;
    }
    std::string path = win32_host_path_op(gm_str(name), WIN32_FILE_READ);
    FILE *f = path.empty() ? nullptr : fopen(path.c_str(), "rb");
    if (!f)
        return bytes;
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) != 0)
        bytes.insert(bytes.end(), buf, buf + n);
    fclose(f);
    return bytes;
}
uint32_t play_sound(uint32_t name, uint32_t flags) {
    if (g_sound_channel >= 0 && host_audio_is_playing(g_sound_channel)) {
        if (flags & 0x10) // SND_NOSTOP: a sound is still playing
            return 0;
        host_audio_stop(g_sound_channel);
    }
    if (!name)
        return 1;
    std::vector<uint8_t> wav = read_sound(name, flags & 4);
    if (wav.size() < 12 || memcmp(wav.data(), "RIFF", 4) || memcmp(wav.data() + 8, "WAVE", 4))
        return 0;
    const uint8_t *fmt = nullptr, *data = nullptr;
    uint32_t data_bytes = 0;
    for (size_t at = 12; at + 8 <= wav.size();) {
        uint32_t n =
            wav[at + 4] | wav[at + 5] << 8 | wav[at + 6] << 16 | uint32_t(wav[at + 7]) << 24;
        n = uint32_t(std::min<size_t>(n, wav.size() - at - 8));
        if (!memcmp(wav.data() + at, "fmt ", 4) && n >= 16)
            fmt = wav.data() + at + 8;
        else if (!memcmp(wav.data() + at, "data", 4)) {
            data = wav.data() + at + 8;
            data_bytes = n;
        }
        at += 8 + n + (n & 1);
    }
    if (!fmt || !data || !data_bytes || (fmt[0] | fmt[1] << 8) != 1)
        return 0;
    if (g_sound_channel < 0)
        g_sound_channel = dx_alloc_audio_channel();
    if (g_sound_channel < 0)
        return 0;
    HostAudioPlay p{};
    p.channel = g_sound_channel;
    p.pcm = data;
    p.bytes = data_bytes;
    p.channels = fmt[2] | fmt[3] << 8;
    p.sample_rate = int32_t(fmt[4] | fmt[5] << 8 | fmt[6] << 16 | uint32_t(fmt[7]) << 24);
    p.bits = fmt[14] | fmt[15] << 8;
    p.loop = (flags & 8) != 0;
    host_audio_play(&p);
    return 1;
}
void snd_play_sound(X86 *c) {
    set_eax(c, play_sound(arg(c, 0), arg(c, 1)));
}
void play_sound_a(X86 *c) {
    uint32_t flags = arg(c, 2);
    // A resource (SND_RESOURCE) or a system alias is not a file the kit has.
    set_eax(c,
            (flags & 0x40000) == 0x40000 || (flags & 0x10000) ? 0 : play_sound(arg(c, 0), flags));
}
void num_devices(X86 *c) {
    set_eax(c, 1);
}
#define W(name, n, fn)                                                                             \
    {"WINMM.dll", #name, n, fn}, {                                                                 \
        "_INMM.dll", #name, n, fn                                                                  \
    }
const ImportShim shims[] = {
    W(waveOutOpen, 6, open_wave),         W(waveOutClose, 1, close_wave),
    W(waveOutPrepareHeader, 3, prepare),  W(waveOutUnprepareHeader, 3, unprepare),
    W(waveOutWrite, 3, write_wave),       W(waveOutPause, 1, pause_wave),
    W(waveOutRestart, 1, restart),        W(waveOutReset, 1, reset_wave),
    W(waveOutGetPosition, 3, position),   W(waveOutSetVolume, 2, set_volume),
    W(waveOutGetVolume, 2, get_volume),   W(waveOutGetNumDevs, 0, num_devices),
    W(waveOutGetDevCapsA, 3, dev_caps_a), W(sndPlaySoundA, 2, snd_play_sound),
    W(PlaySoundA, 3, play_sound_a)};
} // namespace
void waveout_register() {
    imports_register(shims, std::size(shims));
}
// Guest ExitProcess may abandon open wave handles. Release their host channels
// before the host destroys its audio device and synchronization primitives.
void waveout_shutdown() {
    waves.clear();
}
void waveout_frame_pump(X86 *c) {
    if (!c)
        return;
    std::vector<uint32_t> ids;
    for (auto &pair : waves) {
        pump(*pair.second);
        if (!pair.second->done.empty())
            ids.push_back(pair.first);
    }
    for (uint32_t id : ids)
        deliver(c, id);
}
