// mss32.cpp - Miles Sound System 6 (mss32.dll) as a game imports it:
// stdcall exports whose decorated names carry their arity (_AIL_name@bytes).
// Samples play PCM WAVE images and streams decode MP3 through shared host
// audio channels; XMIDI sequences play through the host MIDI synth. One 3D
// provider is offered: its samples are ordinary samples placed by distance
// and direction from the listener (attenuation and pan, recomputed on the
// frame seam). Every entry preserves the guest's stdcall stack.
#include "com.h"
#include "dx.h"
#include "host_api.h"
#include "riff.h"
#include "mp3_source.h"
#include "xmidi.h"
#include "../runtime/imports.h"
#include "../runtime/memory.h"
#include "../runtime/win32.h"
#include "../platform/os.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#include <iterator>
#include <map>

namespace {

const uint32_t SMP_FREE = 1, SMP_DONE = 2, SMP_PLAYING = 4;

int32_t miles_volume_mb(int32_t v) {
    v = std::clamp(v, 0, 127);
    return v == 0 ? -10000
                  : std::clamp((int32_t)std::lround(2000.0 * std::log10(v / 127.0)), -10000, 0);
}

int32_t miles_pan_mb(int32_t p) {
    p = std::clamp(p, 0, 127);
    return std::clamp((p - 64) * 10000 / 63, -10000, 10000);
}

struct Driver {
    uint32_t rate = 22050, bits = 16, channels = 2;
    int master = 127;
};
std::map<uint32_t, Driver> g_drivers;
uint32_t g_next_driver = 0x10000;
int32_t g_preferences[64]{};

struct Sample {
    uint32_t handle = 0, driver = 0;
    std::vector<int16_t> decoded;
    bool alive = false;
    int32_t channel = -1;
    RiffWave wave{};
    int32_t volume = 127, pan = 64;
    uint32_t loops = 1, remaining = 0;
    uint32_t rate = 0; // AIL_set_sample_playback_rate; 0 plays at the file's rate
    bool playing = false;
    // Double-buffered streaming (AIL_set_sample_type + AIL_load_sample_buffer):
    // the game fills two halves alternately and the host plays them as one
    // gapless stream. busy_until[n] is the played-byte count at which half n
    // has been heard and can be refilled.
    bool buffered = false, streaming = false;
    uint32_t format = 3, flags = 0; // DIG_F_STEREO_16, unsigned 8-bit
    uint32_t queued = 0, busy_until[2] = {0, 0};
    int next = 0;
    std::vector<uint8_t> convert;
    // Paused by AIL_stop_sample: the byte offset AIL_resume_sample goes on from.
    bool paused = false;
    uint32_t paused_at = 0;
    // A 3D sample: where it is and how it fades with distance (DirectSound3D's
    // model: full volume inside min, min / distance out to max).
    bool is3d = false;
    float pos[3] = {0, 0, 0};
    float min_dist = 1.0f, max_dist = 1.0e9f;
    int32_t gain_mb = 0, place_pan = 0;
};
std::vector<Sample> g_samples(64);

Sample *sample_for(uint32_t handle) {
    if (!handle || handle > g_samples.size())
        return nullptr;
    Sample &s = g_samples[handle - 1];
    return s.alive ? &s : nullptr;
}

// The sample borrows its WAVE image. The host copies PCM on submission;
// Miles keeps the shared channel reserved until init or handle release.
void sample_stop(Sample &s) {
    if (s.channel >= 0)
        host_audio_stop(s.channel);
    s.playing = false;
    s.remaining = 0;
    s.streaming = false;
    s.queued = s.busy_until[0] = s.busy_until[1] = 0;
    s.next = 0;
}

void sample_reset(Sample &s) {
    sample_stop(s);
    dx_free_audio_channel(s.channel);
    uint32_t handle = s.handle, driver = s.driver;
    s = Sample{};
    s.handle = handle;
    s.driver = driver;
    s.alive = true;
}

int sample_volume(const Sample &s) {
    auto it = g_drivers.find(s.driver);
    return miles_volume_mb(s.volume) +
           miles_volume_mb(it == g_drivers.end() ? 127 : it->second.master);
}

void sample_play(Sample &s) {
    HostAudioPlay p{};
    p.channel = s.channel;
    p.pcm = s.decoded.empty() ? (const void *)(g_mem + s.wave.pcm) : s.decoded.data();
    p.bytes = s.wave.pcm_bytes;
    p.sample_rate = (int32_t)(s.rate ? s.rate : s.wave.rate);
    p.channels = s.wave.channels;
    p.bits = s.wave.bits;
    p.loop = s.loops == 0 ? 1 : 0;
    p.volume = std::max(-10000, sample_volume(s) + (s.is3d ? s.gain_mb : 0));
    p.pan = s.is3d ? s.place_pan : miles_pan_mb(s.pan);
    p.start_offset = s.paused_at < s.wave.pcm_bytes ? s.paused_at : 0;
    s.paused_at = 0;
    host_audio_play(&p);
    s.playing = true;
}

// The host loop flag is boolean. Finite repeats restart at completion on
// the runtime's frame seam (also observed by status), with n total plays.
void sample_update(Sample &s) {
    if (s.buffered) {
        if (s.streaming && !host_audio_voice_remaining_bytes(s.channel))
            s.playing = false;
        return;
    }
    if (!s.playing || host_audio_is_playing(s.channel))
        return;
    if (s.remaining > 1) {
        --s.remaining;
        sample_play(s);
    } else {
        s.remaining = 0;
        s.playing = false;
    }
}

// Use CreateFileA's read resolver, including overlays, drive mapping and
// case folding. Both NULL (ordinary Miles allocation) and FILE_READ_WITH_SIZE
// request a guest allocation here; the returned image begins with file bytes.
void ail_file_read(X86 *c) {
    set_eax(c, 0);
    std::string path = win32_host_path_op(gm_str(arg(c, 0)), WIN32_FILE_READ);
    if (path.empty())
        return;
    int fd = os_fd_open(path.c_str(), OS_O_RDONLY);
    if (fd < 0)
        return;
    OsStat st{};
    if (os_fd_stat(fd, &st) != 0 || !st.is_regular || !st.size || st.size > UINT32_MAX) {
        os_fd_close(fd);
        return;
    }
    uint32_t bytes = (uint32_t)st.size, dest = arg(c, 1);
    bool allocate = dest == 0 || dest == 0xffffffffu;
    if (allocate)
        dest = heap_alloc(bytes);
    if (!dest || !gm_valid(dest, bytes)) {
        if (allocate && dest)
            heap_free(dest);
        os_fd_close(fd);
        return;
    }
    uint32_t got = 0;
    while (got < bytes) {
        int64_t n = os_fd_read(fd, g_mem + dest + got, bytes - got);
        if (n <= 0)
            break;
        got += (uint32_t)n;
    }
    os_fd_close(fd);
    if (got != bytes) {
        if (allocate)
            heap_free(dest);
        return;
    }
    set_eax(c, dest);
}

void ail_mem_free_lock(X86 *c) {
    heap_free(arg(c, 0));
    set_eax(c, 0);
}

void ail_allocate_sample_handle(X86 *c) {
    set_eax(c, 0);
    for (uint32_t i = 0; i < g_samples.size(); ++i) {
        Sample &s = g_samples[i];
        if (s.alive)
            continue;
        s = Sample{};
        s.handle = i + 1;
        s.driver = arg(c, 0);
        s.alive = true;
        set_eax(c, s.handle);
        return;
    }
}

void ail_release_sample_handle(X86 *c) {
    if (Sample *s = sample_for(arg(c, 0))) {
        sample_reset(*s);
        s->alive = false;
    }
    set_eax(c, 0);
}

void ail_init_sample(X86 *c) {
    if (Sample *s = sample_for(arg(c, 0)))
        sample_reset(*s);
    set_eax(c, 0);
}

void ail_set_sample_file(X86 *c) {
    set_eax(c, 0);
    Sample *s = sample_for(arg(c, 0));
    if (!s)
        return;
    sample_stop(*s);
    s->wave = RiffWave{};
    s->decoded.clear();
    uint32_t image = arg(c, 1);
    if (!image || !gm_valid(image, 12))
        return;
    // Miles supplies no length. Read it from RIFF, bounded by an allocation
    // when the image is at its start, and always by the guest arena.
    uint64_t bytes = (uint64_t)rd32(image + 4) + 8;
    uint32_t allocated = heap_size(image);
    if (bytes > UINT32_MAX || (allocated != UINT32_MAX && bytes > allocated))
        return;
    if (riff_parse_wave(image, (uint32_t)bytes, &s->wave))
        set_eax(c, 1);
}

// Named samples carry a byte length, allowing packed MP3 effects as well as RIFF.
void ail_set_named_sample_file(X86 *c) {
    Sample *s = sample_for(arg(c, 0));
    set_eax(c, 0);
    if (!s)
        return;
    sample_stop(*s);
    s->wave = {};
    s->decoded.clear();
    uint32_t data = arg(c, 2), bytes = arg(c, 3);
    if (!data || !bytes || !gm_valid(data, bytes))
        return;
    if (riff_parse_wave(data, bytes, &s->wave)) {
        set_eax(c, 1);
        return;
    }
    Mp3Source source;
    if (!source.open(std::vector<uint8_t>(g_mem + data, g_mem + data + bytes)))
        return;
    std::vector<int16_t> frame;
    while (source.decode_next(frame)) {
        if (s->decoded.size() + frame.size() > 64 * 1024 * 1024) {
            s->decoded.clear();
            return;
        }
        s->decoded.insert(s->decoded.end(), frame.begin(), frame.end());
    }
    s->wave.pcm_bytes = uint32_t(s->decoded.size() * 2);
    s->wave.rate = source.rate();
    s->wave.channels = source.channels();
    s->wave.bits = 16;
    set_eax(c, s->wave.pcm_bytes != 0);
}

// A successful waveOutOpen must populate HDIGDRIVER, not just return zero.
void ail_wave_open(X86 *c) {
    uint32_t out = arg(c, 0), fmt = arg(c, 3);
    set_eax(c, 1);
    if (!out || !gm_valid(out, 4))
        return;
    wr32(out, 0);
    if (!fmt || !gm_valid(fmt, 16) || rd16(fmt) != 1 || !rd32(fmt + 4) ||
        (rd16(fmt + 2) != 1 && rd16(fmt + 2) != 2) || (rd16(fmt + 14) != 8 && rd16(fmt + 14) != 16))
        return;
    uint32_t id = g_next_driver++;
    g_drivers[id] = {rd32(fmt + 4), rd16(fmt + 14), rd16(fmt + 2), 127};
    wr32(out, id);
    if (arg(c, 1) && gm_valid(arg(c, 1), 4))
        wr32(arg(c, 1), id);
    LOGV("mss32: opened digital driver %08x (%u Hz)", id, rd32(fmt + 4));
    set_eax(c, 0);
}
void ail_wave_close(X86 *c) {
    for (auto &s : g_samples)
        if (s.alive && s.driver == arg(c, 0)) {
            sample_reset(s);
            s.alive = false;
        }
    g_drivers.erase(arg(c, 0));
    set_eax(c, 0);
}
void ail_configuration(X86 *c) {
    auto it = g_drivers.find(arg(c, 0));
    if (it != g_drivers.end()) {
        if (arg(c, 1) && gm_valid(arg(c, 1), 4))
            wr32(arg(c, 1), it->second.rate);
        if (arg(c, 2) && gm_valid(arg(c, 2), 4))
            wr32(arg(c, 2), (it->second.channels == 2 ? 2 : 0) | (it->second.bits == 16 ? 1 : 0));
        if (arg(c, 3) && gm_valid(arg(c, 3), 128))
            gm_put_str(arg(c, 3), "Native digital audio", 128);
    }
    set_eax(c, 0);
}
void ail_master_volume(X86 *c) {
    auto it = g_drivers.find(arg(c, 0));
    if (it != g_drivers.end())
        it->second.master = std::clamp((int32_t)arg(c, 1), 0, 127);
    for (auto &s : g_samples)
        if (s.alive && s.channel >= 0 && s.driver == arg(c, 0))
            host_audio_set_volume(s.channel, std::max(-10000, sample_volume(s)));
    set_eax(c, 0);
}
void ail_preference(X86 *c) {
    uint32_t index = arg(c, 0);
    set_eax(c, index < 64 ? g_preferences[index] : 0);
    if (index < 64)
        g_preferences[index] = (int32_t)arg(c, 1);
}
void ail_get_preference(X86 *c) {
    set_eax(c, arg(c, 0) < 64 ? g_preferences[arg(c, 0)] : 0);
}

void ail_start_sample(X86 *c) {
    if (Sample *s = sample_for(arg(c, 0)); s && s->wave.pcm_bytes) {
        if (s->channel < 0)
            s->channel = dx_alloc_audio_channel();
        if (s->channel >= 0) {
            s->remaining = s->loops;
            sample_play(*s);
        }
    }
    set_eax(c, 0);
}

void ail_end_sample(X86 *c) {
    if (Sample *s = sample_for(arg(c, 0))) {
        sample_stop(*s);
        s->paused = false;
        s->paused_at = 0;
    }
    set_eax(c, 0);
}

// AIL_stop_sample pauses: AIL_resume_sample goes on from the same place.
void ail_stop_sample(X86 *c) {
    if (Sample *s = sample_for(arg(c, 0)); s && s->playing && !s->buffered) {
        uint32_t at = s->channel >= 0 ? host_audio_position(s->channel) : 0;
        uint32_t remaining = s->remaining;
        sample_stop(*s);
        s->paused = true;
        s->paused_at = at;
        s->remaining = remaining;
    }
    set_eax(c, 0);
}
void ail_resume_sample(X86 *c) {
    if (Sample *s = sample_for(arg(c, 0)); s && s->paused && s->wave.pcm_bytes) {
        s->paused = false;
        if (s->channel < 0)
            s->channel = dx_alloc_audio_channel();
        if (s->channel >= 0) {
            if (!s->remaining)
                s->remaining = s->loops;
            sample_play(*s);
        }
    }
    set_eax(c, 0);
}

void ail_sample_status(X86 *c) {
    Sample *s = sample_for(arg(c, 0));
    if (s)
        sample_update(*s);
    set_eax(c, !s ? SMP_FREE : s->playing ? SMP_PLAYING : SMP_DONE);
}

void ail_set_sample_volume(X86 *c) {
    if (Sample *s = sample_for(arg(c, 0))) {
        s->volume = std::clamp((int32_t)arg(c, 1), 0, 127);
        if (s->channel >= 0)
            host_audio_set_volume(s->channel, std::max(-10000, sample_volume(*s)));
    }
    set_eax(c, 0);
}

void ail_set_sample_pan(X86 *c) {
    if (Sample *s = sample_for(arg(c, 0))) {
        s->pan = std::clamp((int32_t)arg(c, 1), 0, 127);
        if (s->channel >= 0)
            host_audio_set_pan(s->channel, miles_pan_mb(s->pan));
    }
    set_eax(c, 0);
}

// Engine notes and doppler: the rate the sample plays at, in Hz, from now on.
void ail_set_sample_playback_rate(X86 *c) {
    if (Sample *s = sample_for(arg(c, 0))) {
        s->rate = std::clamp(arg(c, 1), 100u, 200000u);
        if (s->channel >= 0 && s->playing)
            host_audio_set_frequency(s->channel, s->rate);
    }
    set_eax(c, 0);
}

// The smallest double-buffer half a driver accepts at a rate and format
// (DIG_F_*: bit 0 16-bit, bit 1 stereo): about 1/16 s, a multiple of 256.
void ail_minimum_sample_buffer_size(X86 *c) {
    uint32_t rate = std::clamp(arg(c, 1), 8000u, 96000u), format = arg(c, 2);
    uint32_t frame = (format & 1 ? 2u : 1u) * (format & 2 ? 2u : 1u);
    set_eax(c, (rate / 16 * frame + 255) & ~255u);
}

// DIG_F_* (bit 0 16-bit, bit 1 stereo) and DIG_PCM_SIGN (flag 1: signed 8-bit).
void ail_set_sample_type(X86 *c) {
    if (Sample *s = sample_for(arg(c, 0))) {
        s->format = arg(c, 1) & 3;
        s->flags = arg(c, 2);
        s->buffered = true;
    }
    set_eax(c, 0);
}

// Which half the game may fill next: 0 or 1, or -1 while both are still queued.
void ail_sample_buffer_ready(X86 *c) {
    Sample *s = sample_for(arg(c, 0));
    int32_t ready = -1;
    if (s) {
        const uint32_t played = s->streaming ? host_audio_played_bytes(s->channel) : 0;
        for (int k = 0; k < 2 && ready < 0; ++k) {
            int n = (s->next + k) & 1;
            if (!s->streaming || s->busy_until[n] <= played)
                ready = n;
        }
    }
    set_eax(c, (uint32_t)ready);
}

// Hands one half to the host behind whatever is still playing. The first
// buffer starts the stream; a zero-length buffer is the game saying it has no
// more for that half.
void ail_load_sample_buffer(X86 *c) {
    Sample *s = sample_for(arg(c, 0));
    uint32_t n = arg(c, 1) & 1, buf = arg(c, 2), len = arg(c, 3);
    set_eax(c, 0);
    if (!s || !len || !buf || !gm_fits(buf, len))
        return;
    const int channels = s->format & 2 ? 2 : 1, bits = s->format & 1 ? 16 : 8;
    const void *pcm = gm_ptr(buf);
    if (bits == 8 && (s->flags & 1)) { // signed 8-bit: the host plays unsigned
        s->convert.assign((const uint8_t *)pcm, (const uint8_t *)pcm + len);
        for (auto &b : s->convert)
            b ^= 0x80;
        pcm = s->convert.data();
    }
    len -= len % uint32_t(channels * bits / 8);
    if (!len)
        return;
    if (s->channel < 0)
        s->channel = dx_alloc_audio_channel();
    if (s->channel < 0)
        return;
    if (!s->streaming || !host_audio_queue(s->channel, pcm, len)) {
        HostAudioPlay p{};
        p.channel = s->channel;
        p.pcm = pcm;
        p.bytes = len;
        p.sample_rate = (int32_t)(s->rate ? s->rate : 22050);
        p.channels = channels;
        p.bits = bits;
        p.volume = std::max(-10000, sample_volume(*s));
        p.pan = miles_pan_mb(s->pan);
        host_audio_play(&p);
        const int32_t at = host_audio_stream(s->channel);
        if (at < 0)
            return;
        s->streaming = true;
        s->queued = uint32_t(at); // played_bytes counts on from here
        s->busy_until[0] = s->busy_until[1] = 0;
    }
    s->queued += len;
    s->busy_until[n] = s->queued;
    s->next = int(n ^ 1);
    s->buffered = true;
    s->playing = true;
}

void ail_set_sample_loop_count(X86 *c) {
    if (Sample *s = sample_for(arg(c, 0)))
        s->loops = arg(c, 1);
    set_eax(c, 0);
}

void ail_sample_loop_count(X86 *c) {
    Sample *s = sample_for(arg(c, 0));
    set_eax(c, s ? s->loops : 0);
}

// Stream handles own the encoded image, decoder and shared host channel.
// All state is serviced on the guest frame seam; the host copies each PCM
// submission. A refused chunk remains pending until a later frame accepts it.
struct Stream {
    bool alive = false, playing = false;
    int32_t channel = -1, volume = 127;
    uint32_t loops = 1, remaining = 1;
    uint64_t submitted = 0;
    Mp3Source source;
    std::vector<int16_t> pending;
    size_t pending_pos = 0;
};
std::vector<Stream> g_streams(64);

Stream *stream_for(uint32_t handle) {
    if (!handle || handle > g_streams.size())
        return nullptr;
    Stream &s = g_streams[handle - 1];
    return s.alive ? &s : nullptr;
}

// Read through the runtime resolver, sharing CreateFileA's overlays, drive
// mapping and case folding. Open does not play until AIL_start_stream.
void ail_open_stream(X86 *c) {
    set_eax(c, 0);
    uint32_t name = arg(c, 1);
    if (!name || !gm_valid(name, 1))
        return;
    std::string guest = gm_str(name);
    std::string path = win32_host_path_op(guest, WIN32_FILE_READ);
    int fd = path.empty() ? -1 : os_fd_open(path.c_str(), OS_O_RDONLY);
    if (fd < 0) {
        LOGW("mss32: open_stream(%s): cannot open %s", guest.c_str(), path.c_str());
        return;
    }
    OsStat st{};
    if (os_fd_stat(fd, &st) != 0 || !st.is_regular || !st.size || st.size > UINT32_MAX) {
        os_fd_close(fd);
        return;
    }
    std::vector<uint8_t> bytes((size_t)st.size);
    size_t got = 0;
    while (got < bytes.size()) {
        int64_t n = os_fd_read(fd, bytes.data() + got, bytes.size() - got);
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    os_fd_close(fd);
    if (got != bytes.size()) {
        LOGW("mss32: open_stream(%s): short read of %s", guest.c_str(), path.c_str());
        return;
    }
    for (uint32_t i = 0; i < g_streams.size(); ++i) {
        Stream &s = g_streams[i];
        if (s.alive)
            continue;
        s = Stream{};
        if (!s.source.open(bytes)) {
            LOGW("mss32: open_stream(%s): not an MPEG audio file: %s", guest.c_str(), path.c_str());
            return;
        }
        s.channel = dx_alloc_audio_channel();
        if (s.channel < 0) {
            s = Stream{};
            return;
        }
        s.alive = true;
        LOGV("mss32: open_stream(%s): %s, %u Hz, %u channel(s)", guest.c_str(), path.c_str(),
             s.source.rate(), s.source.channels());
        set_eax(c, i + 1);
        return;
    }
}

// Keep one second of appended PCM ahead. Decoder EOF is not playback EOF:
// status stays playing until the host consumes the first play and all queues.
void stream_update(Stream &s) {
    if (!s.playing)
        return;
    uint32_t ahead = s.source.rate() * s.source.channels() * 2;
    while (host_audio_queued_bytes(s.channel) < ahead) {
        if (s.pending.empty()) {
            if (!s.source.decode_next(s.pending)) {
                if (s.loops != 0 && s.remaining <= 1)
                    break;
                if (s.remaining > 1)
                    --s.remaining;
                s.source.seek_frames(0);
                if (!s.source.decode_next(s.pending))
                    break;
            }
            s.pending_pos = 0;
        }
        uint32_t bytes = (uint32_t)(s.pending.size() - s.pending_pos) * 2;
        int32_t taken = host_audio_queue(s.channel, s.pending.data() + s.pending_pos, bytes);
        if (taken <= 0)
            return;
        s.submitted += (uint32_t)taken;
        s.pending_pos += (uint32_t)taken / 2;
        if (s.pending_pos >= s.pending.size())
            s.pending.clear();
    }
    if (s.source.drained() && s.pending.empty() &&
        host_audio_played_bytes(s.channel) >= s.submitted)
        s.playing = false;
}

// Start with one decoded frame, then convert the channel so subsequent
// frames append without restarting playback. Starting again rewinds.
void ail_start_stream(X86 *c) {
    if (Stream *s = stream_for(arg(c, 0))) {
        host_audio_stop(s->channel);
        s->playing = false;
        s->pending.clear();
        s->source.seek_frames(0);
        s->remaining = s->loops;
        if (s->source.decode_next(s->pending)) {
            HostAudioPlay p{};
            p.channel = s->channel;
            p.pcm = s->pending.data();
            p.bytes = (uint32_t)s->pending.size() * 2;
            p.sample_rate = (int32_t)s->source.rate();
            p.channels = (int32_t)s->source.channels();
            p.bits = 16;
            p.volume = miles_volume_mb(s->volume);
            host_audio_play(&p);
            s->submitted = p.bytes;
            s->pending.clear();
            s->playing = host_audio_stream(s->channel) >= 0;
            if (!s->playing)
                host_audio_stop(s->channel);
        }
    }
    set_eax(c, 0);
}

void ail_close_stream(X86 *c) {
    if (Stream *s = stream_for(arg(c, 0))) {
        host_audio_stop(s->channel);
        dx_free_audio_channel(s->channel);
        *s = Stream{};
    }
    set_eax(c, 0);
}

void ail_stream_status(X86 *c) {
    Stream *s = stream_for(arg(c, 0));
    if (s)
        stream_update(*s);
    set_eax(c, s && s->playing ? SMP_PLAYING : SMP_DONE);
}

void ail_set_stream_volume(X86 *c) {
    if (Stream *s = stream_for(arg(c, 0))) {
        s->volume = std::clamp((int32_t)arg(c, 1), 0, 127);
        host_audio_set_volume(s->channel, miles_volume_mb(s->volume));
    }
    set_eax(c, 0);
}

void ail_stream_volume(X86 *c) {
    Stream *s = stream_for(arg(c, 0));
    set_eax(c, s ? (uint32_t)s->volume : 0);
}

void ail_set_stream_loop_count(X86 *c) {
    if (Stream *s = stream_for(arg(c, 0)))
        s->remaining = s->loops = arg(c, 1);
    set_eax(c, 0);
}

// XMIDI sequences play through the host synth, scheduled on the guest frame
// seam against host_millis. Every sequence shares the synth's sixteen
// channels, as they share one MIDI device under Miles; each remembers the
// notes it holds so stopping one leaves the others sounding.
const uint32_t SEQ_FREE = 1, SEQ_DONE = 2, SEQ_PLAYING = 4, SEQ_STOPPED = 8;
const uint32_t MIDI_DRIVER = 0x20000;

bool g_midi_open = false;
int32_t g_xmidi_master = 127;

struct Sequence {
    bool alive = false;
    uint32_t status = SEQ_DONE;
    XmidiSequence xmi;
    size_t next = 0;
    // Elapsed time in ticks x 100000: milliseconds x 120 Hz x tempo percent.
    uint64_t clock = 0;
    uint32_t last_ms = 0;
    uint32_t loops = 1, remaining = 1, tempo = 100;
    // The volume heard, and the fade toward `target` that set_sequence_volume
    // asked for: linear over fade_ms from fade_from at fade_start.
    int32_t volume = 127, target = 127, fade_from = 127;
    uint32_t fade_start = 0, fade_ms = 0;
    uint8_t channel_volume[16]{};
    uint8_t held[16][128]{}; // note-ons not yet ended, per channel and key
};
std::vector<Sequence> g_sequences(16);

Sequence *sequence_for(uint32_t handle) {
    if (!handle || handle > g_sequences.size())
        return nullptr;
    Sequence &s = g_sequences[handle - 1];
    return s.alive ? &s : nullptr;
}

void sequence_send_volume(const Sequence &s, uint32_t ch) {
    int32_t level = s.channel_volume[ch] * s.volume * g_xmidi_master / (127 * 127);
    host_midi_short(0xb0u | ch | 7u << 8 | (uint32_t)std::clamp(level, 0, 127) << 16);
}

void sequence_send_volumes(const Sequence &s) {
    for (uint32_t ch = 0; ch < 16; ++ch)
        if (s.xmi.channels & (1u << ch))
            sequence_send_volume(s, ch);
}

void sequence_send(Sequence &s, const XmidiEvent &e) {
    if (!e.message) {
        host_midi_sysex(e.sysex.data(), (uint32_t)e.sysex.size());
        return;
    }
    uint32_t ch = e.message & 15, high = e.message & 0xf0, data1 = (e.message >> 8) & 127;
    if (high == 0xb0 && data1 == 7) {
        s.channel_volume[ch] = (uint8_t)(e.message >> 16);
        sequence_send_volume(s, ch);
        return;
    }
    if (high == 0x90 && (e.message >> 16)) {
        if (s.held[ch][data1] < 255)
            ++s.held[ch][data1];
    } else if (high == 0x80 || high == 0x90) {
        if (!s.held[ch][data1])
            return; // already silenced by a stop
        --s.held[ch][data1];
    }
    host_midi_short(e.message);
}

void sequence_silence(Sequence &s) {
    for (uint32_t ch = 0; ch < 16; ++ch)
        for (uint32_t note = 0; note < 128; ++note)
            for (; s.held[ch][note]; --s.held[ch][note])
                host_midi_short(0x80u | ch | note << 8);
}

void sequence_rewind(Sequence &s) {
    s.next = 0;
    s.clock = 0;
    std::fill(std::begin(s.channel_volume), std::end(s.channel_volume), 100);
    sequence_send_volumes(s);
}

void sequence_update(Sequence &s) {
    if (s.status != SEQ_PLAYING)
        return;
    uint32_t now = host_millis(), dt = now - s.last_ms;
    s.last_ms = now;
    if (s.volume != s.target) {
        uint32_t into = now - s.fade_start;
        s.volume = into >= s.fade_ms ? s.target
                                     : s.fade_from + (s.target - s.fade_from) * (int32_t)into /
                                                         (int32_t)s.fade_ms;
        sequence_send_volumes(s);
    }
    s.clock += (uint64_t)dt * XMIDI_HZ * s.tempo;
    const uint64_t scale = 1000 * 100, length = (uint64_t)s.xmi.ticks * scale;
    // A late frame may cross a loop; bound the work and keep the time owed.
    for (uint32_t budget = 0; budget < 4096; ++budget) {
        if (s.next == s.xmi.events.size()) {
            if (s.clock < length)
                return;
            if (s.loops != 0 && s.remaining <= 1) {
                sequence_silence(s);
                s.status = SEQ_DONE;
                return;
            }
            if (s.remaining > 1)
                --s.remaining;
            uint64_t over = length ? s.clock - length : 0;
            sequence_silence(s);
            sequence_rewind(s);
            s.clock = over;
            if (s.xmi.events.empty())
                return;
        }
        const XmidiEvent &e = s.xmi.events[s.next];
        if ((uint64_t)e.tick * scale > s.clock)
            return;
        ++s.next;
        sequence_send(s, e);
    }
}

void sequence_end(Sequence &s) {
    sequence_silence(s);
    s.status = SEQ_DONE;
}

// HMDIDRIVER: the one MIDI device, the host synth. With no synth it still
// opens, and the sequences keep time with nothing heard, as with midiOut.
void ail_midi_out_open(X86 *c) {
    uint32_t out = arg(c, 0);
    if (!g_midi_open) {
        std::string sf2 = win32_midi_soundfont_path();
        g_midi_open = true;
        if (!host_midi_open(sf2.empty() ? nullptr : sf2.c_str()))
            LOGW("mss32: no MIDI synth, so the music keeps time unheard");
    }
    if (out && gm_valid(out, 4))
        wr32(out, MIDI_DRIVER);
    if (arg(c, 1) && gm_valid(arg(c, 1), 4))
        wr32(arg(c, 1), MIDI_DRIVER);
    set_eax(c, 0);
}

void ail_allocate_sequence_handle(X86 *c) {
    set_eax(c, 0);
    for (uint32_t i = 0; i < g_sequences.size(); ++i)
        if (!g_sequences[i].alive) {
            g_sequences[i] = Sequence{};
            g_sequences[i].alive = true;
            set_eax(c, i + 1);
            return;
        }
}

void ail_release_sequence_handle(X86 *c) {
    if (Sequence *s = sequence_for(arg(c, 0))) {
        sequence_end(*s);
        *s = Sequence{};
    }
    set_eax(c, 0);
}

// Miles reads the image in place and has no length for it, so the IFF
// headers give it, bounded by the allocation and the guest arena.
void ail_init_sequence(X86 *c) {
    set_eax(c, 0);
    Sequence *s = sequence_for(arg(c, 0));
    uint32_t image = arg(c, 1), index = arg(c, 2);
    if (!s)
        return;
    sequence_end(*s);
    s->xmi = XmidiSequence{};
    if (!image || !gm_valid(image, 12))
        return;
    uint32_t available = GUEST_SIZE - image, allocated = heap_size(image);
    if (allocated != UINT32_MAX)
        available = std::min(available, allocated);
    uint32_t bytes = xmidi_image_bytes(g_mem + image, available);
    if (!bytes || !xmidi_parse(g_mem + image, bytes, index, s->xmi)) {
        LOGW("mss32: init_sequence(%u): sequence %u of the image at %08x is not XMIDI", arg(c, 0),
             index, image);
        return;
    }
    LOGV("mss32: init_sequence(%u): %zu events, %.1f s", arg(c, 0), s->xmi.events.size(),
         s->xmi.ticks / double(XMIDI_HZ));
    s->loops = s->remaining = 1;
    s->tempo = 100;
    s->volume = s->target = 127;
    set_eax(c, 1);
}

void ail_start_sequence(X86 *c) {
    if (Sequence *s = sequence_for(arg(c, 0)); s && !s->xmi.events.empty()) {
        sequence_silence(*s);
        sequence_rewind(*s);
        s->remaining = s->loops;
        s->last_ms = host_millis();
        s->status = SEQ_PLAYING;
        sequence_update(*s);
    }
    set_eax(c, 0);
}

// Stop pauses where it is; resume carries on from there. The notes that
// were sounding are released, not held through the pause.
void ail_stop_sequence(X86 *c) {
    if (Sequence *s = sequence_for(arg(c, 0)); s && s->status == SEQ_PLAYING) {
        sequence_update(*s);
        if (s->status == SEQ_PLAYING) {
            sequence_silence(*s);
            s->status = SEQ_STOPPED;
        }
    }
    set_eax(c, 0);
}

void ail_resume_sequence(X86 *c) {
    if (Sequence *s = sequence_for(arg(c, 0)); s && s->status == SEQ_STOPPED) {
        s->last_ms = host_millis();
        s->status = SEQ_PLAYING;
        sequence_send_volumes(*s);
    }
    set_eax(c, 0);
}

void ail_end_sequence(X86 *c) {
    if (Sequence *s = sequence_for(arg(c, 0)))
        sequence_end(*s);
    set_eax(c, 0);
}

void ail_sequence_status(X86 *c) {
    Sequence *s = sequence_for(arg(c, 0));
    if (s)
        sequence_update(*s);
    set_eax(c, s ? s->status : SEQ_FREE);
}

// 0 loops forever; n plays n times in all. A change while playing counts
// from the pass under way.
void ail_set_sequence_loop_count(X86 *c) {
    if (Sequence *s = sequence_for(arg(c, 0)))
        s->remaining = s->loops = arg(c, 1);
    set_eax(c, 0);
}

// Percent of the sequence's own tempo, from now on. The ramp time is not
// modelled: the new tempo applies at once.
void ail_set_sequence_tempo(X86 *c) {
    if (Sequence *s = sequence_for(arg(c, 0))) {
        sequence_update(*s);
        s->tempo = std::clamp(arg(c, 1), 1u, 1000u);
    }
    set_eax(c, 0);
}

// 0-127, reached linearly over `ms`.
// The volume a sequence is fading to (or holds), 0..127.
void ail_sequence_volume(X86 *c) {
    Sequence *s = sequence_for(arg(c, 0));
    set_eax(c, s ? (uint32_t)s->target : 0);
}

void ail_set_sequence_volume(X86 *c) {
    if (Sequence *s = sequence_for(arg(c, 0))) {
        s->target = std::clamp((int32_t)arg(c, 1), 0, 127);
        s->fade_from = s->volume;
        s->fade_start = host_millis();
        s->fade_ms = arg(c, 2);
        if (!s->fade_ms || s->status != SEQ_PLAYING) {
            s->volume = s->target;
            if (s->status == SEQ_PLAYING)
                sequence_send_volumes(*s);
        }
    }
    set_eax(c, 0);
}

void ail_set_xmidi_master_volume(X86 *c) {
    g_xmidi_master = std::clamp((int32_t)arg(c, 1), 0, 127);
    for (auto &s : g_sequences)
        if (s.alive && s.status == SEQ_PLAYING)
            sequence_send_volumes(s);
    set_eax(c, 0);
}

void ail_xmidi_master_volume(X86 *c) {
    set_eax(c, (uint32_t)g_xmidi_master);
}

void ail_shutdown(X86 *c) {
    for (auto &s : g_sequences)
        if (s.alive) {
            sequence_end(s);
            s = Sequence{};
        }
    if (g_midi_open)
        host_midi_close();
    g_midi_open = false;
    g_xmidi_master = 127;
    set_eax(c, 0);
}

// --- The 3D provider. One provider, opened by name like any of the
// DirectSound3D ones a game looks for; its samples are 2D samples placed
// against one listener.
const uint32_t PROVIDER_3D = 0x3d000001u, LISTENER_3D = 0x3d100001u;
const char *const k_provider_name = "DirectSound3D Software Emulation";
uint32_t g_provider_name = 0; // the name in guest memory, for the enumerator
struct Listener {
    float pos[3] = {0, 0, 0};
    float front[3] = {0, 0, 1}, up[3] = {0, 1, 0};
} g_listener;

// AIL_enumerate_3D_providers(HPROENUM *next, HPROVIDER *dest, char **name)
void ail_enumerate_3d_providers(X86 *c) {
    uint32_t next = arg(c, 0), dest = arg(c, 1), name = arg(c, 2);
    set_eax(c, 0);
    if (!next || !gm_valid(next, 4) || rd32(next) != 0)
        return;
    if (!g_provider_name || gm_str(g_provider_name) != k_provider_name) {
        g_provider_name = heap_alloc(64, true);
        if (!g_provider_name)
            return;
        gm_put_str(g_provider_name, k_provider_name, 64);
    }
    wr32(next, 1);
    if (dest && gm_valid(dest, 4))
        wr32(dest, PROVIDER_3D);
    if (name && gm_valid(name, 4))
        wr32(name, g_provider_name);
    set_eax(c, 1);
}
void ail_open_3d_provider(X86 *c) {
    set_eax(c, arg(c, 0) == PROVIDER_3D ? 0 : 1); // M3D_NOERR, M3D_NOTFOUND
}
// AIL_3D_provider_attribute(provider, name, value*): the sample budget.
void ail_3d_provider_attribute(X86 *c) {
    uint32_t out = arg(c, 2);
    if (out && gm_valid(out, 4))
        wr32(out, gm_str(arg(c, 1)) == "Maximum supported samples" ? 32u : 0u);
    set_eax(c, 0);
}
void ail_open_3d_listener(X86 *c) {
    g_listener = Listener{};
    set_eax(c, arg(c, 0) == PROVIDER_3D ? LISTENER_3D : 0);
}
void ail_allocate_3d_sample_handle(X86 *c) {
    set_eax(c, 0);
    if (arg(c, 0) != PROVIDER_3D)
        return;
    for (uint32_t i = 0; i < g_samples.size(); ++i) {
        Sample &s = g_samples[i];
        if (s.alive)
            continue;
        s = Sample{};
        s.handle = i + 1;
        s.alive = true;
        s.is3d = true;
        set_eax(c, s.handle);
        return;
    }
}
float f_arg(X86 *c, int i) {
    uint32_t bits = arg(c, i);
    float f;
    memcpy(&f, &bits, 4);
    return std::isfinite(f) ? f : 0.0f;
}
// Where a 3D sample sits relative to the listener: the attenuation (hundredths
// of a dB) and the pan its direction gives, Miles's left-handed axes.
void place_3d(Sample &s) {
    float d[3];
    for (int k = 0; k < 3; ++k)
        d[k] = s.pos[k] - g_listener.pos[k];
    float dist = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    float mn = s.min_dist > 0 ? s.min_dist : 1.0f;
    float gain = dist <= mn ? 1.0f : mn / std::min(dist, std::max(s.max_dist, mn));
    s.gain_mb =
        gain > 0 ? std::max(-10000, (int32_t)std::lround(2000.0 * std::log10(gain))) : -10000;
    const float *f = g_listener.front, *u = g_listener.up;
    float right[3] = {u[1] * f[2] - u[2] * f[1], u[2] * f[0] - u[0] * f[2],
                      u[0] * f[1] - u[1] * f[0]};
    float rl = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
    float side = dist > 1e-4f && rl > 1e-6f
                     ? (d[0] * right[0] + d[1] * right[1] + d[2] * right[2]) / (dist * rl)
                     : 0.0f;
    // Full left or right is -/+ 20 dB on the far side, not silence.
    s.place_pan = (int32_t)std::lround(std::clamp(side, -1.0f, 1.0f) * 2000.0f);
}
void apply_3d(Sample &s) {
    place_3d(s);
    if (s.channel >= 0 && s.playing) {
        host_audio_set_volume(s.channel, std::max(-10000, sample_volume(s) + s.gain_mb));
        host_audio_set_pan(s.channel, s.place_pan);
    }
}
Sample *sample3d_for(uint32_t h) {
    Sample *s = sample_for(h);
    return s && s->is3d ? s : nullptr;
}
// AIL_set_3D_sample_file(sample, file_image): the WAVE image, as for 2D.
void ail_set_3d_sample_file(X86 *c) {
    set_eax(c, 0);
    Sample *s = sample3d_for(arg(c, 0));
    if (!s)
        return;
    sample_stop(*s);
    s->paused = false;
    s->wave = RiffWave{};
    s->decoded.clear();
    uint32_t image = arg(c, 1);
    if (!image || !gm_valid(image, 12))
        return;
    uint64_t bytes = (uint64_t)rd32(image + 4) + 8;
    uint32_t allocated = heap_size(image);
    if (bytes > UINT32_MAX || (allocated != UINT32_MAX && bytes > allocated))
        return;
    if (riff_parse_wave(image, (uint32_t)bytes, &s->wave)) {
        // DirectSound3D places mono sounds; a stereo one plays as recorded.
        set_eax(c, 1);
    }
}
void ail_start_3d_sample(X86 *c) {
    if (Sample *s = sample3d_for(arg(c, 0)); s && s->wave.pcm_bytes) {
        if (s->channel < 0)
            s->channel = dx_alloc_audio_channel();
        if (s->channel >= 0) {
            s->paused = false;
            s->paused_at = 0;
            s->remaining = s->loops;
            place_3d(*s);
            sample_play(*s);
        }
    }
    set_eax(c, 0);
}
void ail_stop_3d_sample(X86 *c) {
    if (sample3d_for(arg(c, 0)))
        ail_stop_sample(c);
    set_eax(c, 0);
}
void ail_resume_3d_sample(X86 *c) {
    if (Sample *s = sample3d_for(arg(c, 0)); s && s->paused)
        place_3d(*s);
    ail_resume_sample(c);
}
void ail_end_3d_sample(X86 *c) {
    if (sample3d_for(arg(c, 0)))
        ail_end_sample(c);
    set_eax(c, 0);
}
void ail_3d_sample_status(X86 *c) {
    Sample *s = sample3d_for(arg(c, 0));
    if (s)
        sample_update(*s);
    set_eax(c, !s ? SMP_FREE : s->playing ? SMP_PLAYING : SMP_DONE);
}
void ail_release_3d_sample_handle(X86 *c) {
    if (Sample *s = sample3d_for(arg(c, 0))) {
        sample_reset(*s);
        s->alive = false;
    }
    set_eax(c, 0);
}
void ail_set_3d_sample_volume(X86 *c) {
    if (Sample *s = sample3d_for(arg(c, 0))) {
        s->volume = std::clamp((int32_t)arg(c, 1), 0, 127);
        apply_3d(*s);
    }
    set_eax(c, 0);
}
void ail_set_3d_sample_loop_count(X86 *c) {
    if (Sample *s = sample3d_for(arg(c, 0)))
        s->loops = arg(c, 1);
    set_eax(c, 0);
}
void ail_3d_sample_loop_count(X86 *c) {
    Sample *s = sample3d_for(arg(c, 0));
    set_eax(c, s ? s->loops : 0);
}
void ail_set_3d_sample_playback_rate(X86 *c) {
    if (Sample *s = sample3d_for(arg(c, 0))) {
        s->rate = std::clamp(arg(c, 1), 100u, 200000u);
        if (s->channel >= 0 && s->playing)
            host_audio_set_frequency(s->channel, s->rate);
    }
    set_eax(c, 0);
}
// AIL_set_3D_sample_distances(sample, max_dist, min_dist)
void ail_set_3d_sample_distances(X86 *c) {
    if (Sample *s = sample3d_for(arg(c, 0))) {
        s->max_dist = f_arg(c, 1);
        s->min_dist = f_arg(c, 2);
        apply_3d(*s);
    }
    set_eax(c, 0);
}
void ail_3d_sample_distances(X86 *c) {
    Sample *s = sample3d_for(arg(c, 0));
    if (arg(c, 1) && gm_valid(arg(c, 1), 4))
        wrf32(arg(c, 1), s ? s->max_dist : 0.0f);
    if (arg(c, 2) && gm_valid(arg(c, 2), 4))
        wrf32(arg(c, 2), s ? s->min_dist : 0.0f);
    set_eax(c, 0);
}
// AIL_set_3D_position(object, x, y, z): a sample or the listener.
void ail_set_3d_position(X86 *c) {
    const float p[3] = {f_arg(c, 1), f_arg(c, 2), f_arg(c, 3)};
    if (arg(c, 0) == LISTENER_3D) {
        memcpy(g_listener.pos, p, sizeof p);
        for (auto &s : g_samples)
            if (s.alive && s.is3d && s.playing)
                apply_3d(s);
    } else if (Sample *s = sample3d_for(arg(c, 0))) {
        memcpy(s->pos, p, sizeof p);
        apply_3d(*s);
    }
    set_eax(c, 0);
}
void ail_3d_position(X86 *c) {
    const float *p = arg(c, 0) == LISTENER_3D ? g_listener.pos : nullptr;
    if (Sample *s = sample3d_for(arg(c, 0)))
        p = s->pos;
    for (int k = 0; k < 3; ++k)
        if (arg(c, 1 + k) && gm_valid(arg(c, 1 + k), 4))
            wrf32(arg(c, 1 + k), p ? p[k] : 0.0f);
    set_eax(c, 0);
}
// AIL_set_3D_orientation(object, front x y z, up x y z): the listener's turns
// the pan; a sample's own facing (cones) is not modelled.
void ail_set_3d_orientation(X86 *c) {
    if (arg(c, 0) == LISTENER_3D) {
        for (int k = 0; k < 3; ++k) {
            g_listener.front[k] = f_arg(c, 1 + k);
            g_listener.up[k] = f_arg(c, 4 + k);
        }
        for (auto &s : g_samples)
            if (s.alive && s.is3d && s.playing)
                apply_3d(s);
    }
    set_eax(c, 0);
}

// AIL_file_size(filename): the bytes AIL_file_read would load, or -1.
void ail_file_size(X86 *c) {
    set_eax(c, 0xffffffffu);
    std::string path = win32_host_path_op(gm_str(arg(c, 0)), WIN32_FILE_READ);
    int fd = path.empty() ? -1 : os_fd_open(path.c_str(), OS_O_RDONLY);
    if (fd < 0)
        return;
    OsStat st{};
    if (os_fd_stat(fd, &st) == 0 && st.is_regular && st.size <= INT32_MAX)
        set_eax(c, (uint32_t)st.size);
    os_fd_close(fd);
}
// AIL_get_DirectSound_info(sample, LPDIRECTSOUND*, LPDIRECTSOUNDBUFFER*):
// there is no DirectSound object behind the samples to hand over.
void ail_get_directsound_info(X86 *c) {
    if (arg(c, 1) && gm_valid(arg(c, 1), 4))
        wr32(arg(c, 1), 0);
    if (arg(c, 2) && gm_valid(arg(c, 2), 4))
        wr32(arg(c, 2), 0);
    set_eax(c, 0);
}
// AIL_pause_stream(stream, onoff): pausing silences it; resuming starts the
// stream again from its start, which is what a menu's music does anyway.
void ail_pause_stream(X86 *c) {
    if (Stream *s = stream_for(arg(c, 0))) {
        if (arg(c, 1)) {
            host_audio_stop(s->channel);
            s->playing = false;
        } else if (!s->playing) {
            ail_start_stream(c);
            return;
        }
    }
    set_eax(c, 0);
}
void ail_set_stream_pan(X86 *c) {
    if (Stream *s = stream_for(arg(c, 0)))
        host_audio_set_pan(s->channel, miles_pan_mb((int32_t)arg(c, 1)));
    set_eax(c, 0);
}

void ret0(X86 *c) {
    set_eax(c, 0);
}
void ret1(X86 *c) {
    set_eax(c, 1);
}
void ret_done(X86 *c) {
    set_eax(c, SMP_DONE);
}

#define AIL(name, bytes, fn) {"mss32.dll", "_AIL_" #name "@" #bytes, (bytes) / 4, fn}

const ImportShim g_mss32_shims[] = {
    AIL(startup, 0, ret1),
    AIL(shutdown, 0, ail_shutdown),
    AIL(set_preference, 8, ail_preference),
    AIL(get_preference, 4, ail_get_preference),
    AIL(waveOutOpen, 16, ail_wave_open),
    AIL(waveOutClose, 4, ail_wave_close),
    AIL(digital_configuration, 16, ail_configuration),
    AIL(set_digital_master_volume, 8, ail_master_volume),
    AIL(set_named_sample_file, 20, ail_set_named_sample_file),
    AIL(mem_free_lock, 4, ail_mem_free_lock),
    AIL(file_read, 8, ail_file_read),
    AIL(allocate_sample_handle, 4, ail_allocate_sample_handle),
    AIL(release_sample_handle, 4, ail_release_sample_handle),
    AIL(init_sample, 4, ail_init_sample),
    AIL(set_sample_file, 12, ail_set_sample_file),
    AIL(start_sample, 4, ail_start_sample),
    AIL(end_sample, 4, ail_end_sample),
    AIL(sample_status, 4, ail_sample_status),
    AIL(set_sample_volume, 8, ail_set_sample_volume),
    AIL(set_sample_pan, 8, ail_set_sample_pan),
    AIL(set_sample_loop_count, 8, ail_set_sample_loop_count),
    AIL(set_sample_playback_rate, 8, ail_set_sample_playback_rate),
    AIL(set_sample_type, 12, ail_set_sample_type),
    AIL(load_sample_buffer, 16, ail_load_sample_buffer),
    AIL(sample_buffer_ready, 4, ail_sample_buffer_ready),
    AIL(minimum_sample_buffer_size, 12, ail_minimum_sample_buffer_size),
    AIL(sample_loop_count, 4, ail_sample_loop_count),
    AIL(set_sample_reverb, 16, ret0),
    AIL(open_stream, 12, ail_open_stream),
    AIL(start_stream, 4, ail_start_stream),
    AIL(close_stream, 4, ail_close_stream),
    AIL(stream_status, 4, ail_stream_status),
    AIL(set_stream_volume, 8, ail_set_stream_volume),
    AIL(stream_volume, 4, ail_stream_volume),
    AIL(set_stream_loop_count, 8, ail_set_stream_loop_count),
    AIL(midiOutOpen, 12, ail_midi_out_open),
    AIL(set_XMIDI_master_volume, 8, ail_set_xmidi_master_volume),
    AIL(XMIDI_master_volume, 4, ail_xmidi_master_volume),
    AIL(allocate_sequence_handle, 4, ail_allocate_sequence_handle),
    AIL(release_sequence_handle, 4, ail_release_sequence_handle),
    AIL(init_sequence, 12, ail_init_sequence),
    AIL(start_sequence, 4, ail_start_sequence),
    AIL(stop_sequence, 4, ail_stop_sequence),
    AIL(resume_sequence, 4, ail_resume_sequence),
    AIL(end_sequence, 4, ail_end_sequence),
    AIL(sequence_status, 4, ail_sequence_status),
    AIL(set_sequence_loop_count, 8, ail_set_sequence_loop_count),
    AIL(set_sequence_tempo, 12, ail_set_sequence_tempo),
    AIL(set_sequence_volume, 12, ail_set_sequence_volume),
    AIL(sequence_volume, 4, ail_sequence_volume),
    AIL(enumerate_3D_providers, 12, ail_enumerate_3d_providers),
    AIL(open_3D_provider, 4, ail_open_3d_provider),
    AIL(close_3D_provider, 4, ret0),
    AIL(set_3D_provider_preference, 12, ret0),
    AIL(3D_provider_attribute, 12, ail_3d_provider_attribute),
    AIL(open_3D_listener, 4, ail_open_3d_listener),
    AIL(close_3D_listener, 4, ret0),
    AIL(allocate_3D_sample_handle, 4, ail_allocate_3d_sample_handle),
    AIL(release_3D_sample_handle, 4, ail_release_3d_sample_handle),
    AIL(set_3D_sample_file, 8, ail_set_3d_sample_file),
    AIL(start_3D_sample, 4, ail_start_3d_sample),
    AIL(stop_3D_sample, 4, ail_stop_3d_sample),
    AIL(resume_3D_sample, 4, ail_resume_3d_sample),
    AIL(end_3D_sample, 4, ail_end_3d_sample),
    AIL(3D_sample_status, 4, ail_3d_sample_status),
    AIL(set_3D_sample_volume, 8, ail_set_3d_sample_volume),
    AIL(set_3D_sample_loop_count, 8, ail_set_3d_sample_loop_count),
    AIL(3D_sample_loop_count, 4, ail_3d_sample_loop_count),
    AIL(set_3D_sample_playback_rate, 8, ail_set_3d_sample_playback_rate),
    AIL(set_3D_sample_distances, 12, ail_set_3d_sample_distances),
    AIL(3D_sample_distances, 12, ail_3d_sample_distances),
    AIL(set_3D_position, 16, ail_set_3d_position),
    AIL(3D_position, 16, ail_3d_position),
    AIL(set_3D_orientation, 28, ail_set_3d_orientation),
    AIL(3D_update_position, 8, ret0),
    AIL(stop_sample, 4, ail_stop_sample),
    AIL(resume_sample, 4, ail_resume_sample),
    AIL(file_size, 4, ail_file_size),
    AIL(get_DirectSound_info, 12, ail_get_directsound_info),
    AIL(lock, 0, ret0),
    AIL(unlock, 0, ret0),
    AIL(set_redist_directory, 4, ret0),
    AIL(pause_stream, 8, ail_pause_stream),
    AIL(set_stream_pan, 8, ail_set_stream_pan),
    AIL(auto_service_stream, 8, ret0),
    AIL(register_stream_callback, 8, ret0),
    // DLS collections and MIDI conversion: nothing to download into, so a
    // game's DLS synthesiser and its MIDI go unopened.
    AIL(DLS_open, 28, ret0),
    AIL(DLS_close, 8, ret0),
    AIL(DLS_load_file, 12, ret0),
    AIL(MIDI_to_XMI, 20, ret0),
};

} // namespace

void mss32_frame_pump(X86 *c) {
    if (!c)
        return;
    for (auto &s : g_samples)
        if (s.alive)
            sample_update(s);
    for (auto &s : g_streams)
        if (s.alive)
            stream_update(s);
    for (auto &s : g_sequences)
        if (s.alive)
            sequence_update(s);
}

void mss32_register() {
    static bool done = false;
    if (done)
        return;
    done = true;
    imports_register(g_mss32_shims, std::size(g_mss32_shims));
}
