// Bink and Smacker video imports decode through FFmpeg when available. A
// build without it returns a finished Bink record and refuses Smacker files.
// All decoder state stays on the host, keyed by a 32-bit guest record address.
#include "dx.h"
#include "com.h"
#include "host_api.h"
#include "video_frame.h"
#include "../runtime/imports.h"
#include "../runtime/memory.h"
#include "../runtime/win32.h"
#include "../platform/os.h"

#include <algorithm>
#include <cmath>
#include <errno.h>
#include <string.h>
#include <cstring>
#include <iterator>
#include <array>
#include <map>
#include <vector>

#ifdef RECOMP_HAVE_FFMPEG
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}
#include <deque>
#include <map>
#include <memory>
#include <vector>
#endif

namespace {

constexpr uint32_t BINK_RECORD_BYTES = 0x100;
constexpr uint32_t BINK_FILE_HANDLE = 0x00800000;
constexpr uint32_t BINK_FROM_MEMORY = 0x04000000;
uint32_t g_error_string = 0;
char g_error[512] = {};
int record_override = -1;
bool sdk_record() {
    return record_override < 0 ? RECOMP_BINK_SDK_RECORD != 0 : record_override != 0;
}
constexpr uint32_t FRAMEBUFFERS_BYTES = 120, SUMMARY_BYTES = 124, REALTIME_BYTES = 56;
struct Plane {
    uint32_t address = 0, pitch = 0, width = 0, height = 0;
};
struct Record {
    uint32_t width = 0, height = 0, count = 0, current = 1, last = 0, flags = 0, file_bytes = 0,
             fps_num = 30, fps_den = 1, registered = 0, sets = 0, decoded = 0, skipped = 0, t0 = 0;
    bool sdk = sdk_record(), paused = false;
    std::array<Plane, 8> planes{};
};
#ifndef RECOMP_HAVE_FFMPEG
std::map<uint32_t, Record> fallback_records;
#endif

void ret0(X86 *c) {
    set_eax(c, 0);
}
void ret1(X86 *c) {
    set_eax(c, 1);
}

bool video_error(const char *text) {
    snprintf(g_error, sizeof g_error, "%s", text);
    LOGW("bink: %s", g_error);
    return false;
}

bool check_open_flags(uint32_t flags) {
    if ((flags & BINK_FROM_MEMORY) && (flags & BINK_FILE_HANDLE))
        return video_error("memory and file-handle flags cannot be combined");
    uint32_t ignored = flags & ~(BINK_FILE_HANDLE | BINK_FROM_MEMORY);
    if (ignored)
        LOGV("bink: ignoring open flags %08x", ignored);
    return true;
}
bool memory_span(uint32_t address, uint32_t &length) {
    if (!address || !gm_valid(address, 8))
        return video_error("memory video header is outside guest memory");
    const uint32_t marker = rd32(address);
    const uint64_t size = uint64_t(rd32(address + 4)) + 8;
    if ((marker & 0xffffff) != 0x4b4942 || size < 44 || size > UINT32_MAX ||
        !gm_valid(address, uint32_t(size)))
        return video_error("invalid or out-of-range memory video size");
    length = uint32_t(size);
    return true;
}
bool guest_span(uint32_t p, uint64_t size) {
    return p && size <= UINT32_MAX && gm_valid(p, uint32_t(size));
}
void write_record(uint32_t rec, const Record &p) {
    wr32(rec, p.width);
    wr32(rec + 4, p.height);
    wr32(rec + 8, p.count);
    wr32(rec + 12, p.current);
    wr32(rec + 16, p.sdk ? p.last : p.count);
    wr32(rec + 20, p.sdk ? p.fps_num : p.current);
    if (p.sdk) {
        wr32(rec + 24, p.fps_den);
        wr32(rec + 32, p.flags);
        wr32(rec + 40, p.file_bytes);
        wr32(rec + 0xb8, p.registered);
    }
}

#ifdef RECOMP_HAVE_FFMPEG
bool decoder_error(const char *operation, int code) {
    char detail[AV_ERROR_MAX_STRING_SIZE], message[512];
    av_strerror(code, detail, sizeof detail);
    snprintf(message, sizeof message, "%s: %s", operation, detail);
    return video_error(message);
}

// Only the guest baton holder touches a player. Audio service reads ahead
// without advancing the visible frame: compressed video packets are retained
// for DoFrame, and the host mixer copies every submitted PCM chunk.
struct BinkPlayer : Record {
    AVFormatContext *input = nullptr;
    AVIOContext *io = nullptr;
    int file_fd = -1;
    int64_t file_start = 0, file_length = 0, file_position = 0;
    uint32_t memory_base = 0;
    AVCodecContext *video = nullptr, *audio = nullptr;
    AVFrame *frame = nullptr, *audio_frame = nullptr;
    std::deque<AVPacket *> video_packets;
    std::vector<int16_t> pending;
    size_t pending_pos = 0;
    int video_index = -1, audio_index = -1;
    int32_t channel = -1;
    AVRational fps{};
    uint32_t paused_at = 0;
    bool eof = false, flushed = false, failed = false;
    bool have_frame = false, audio_started = false, audio_unavailable = false, seeking = false;
    // A Smacker player shares the demuxer and audio path but owns a
    // different guest struct, which the Bink record writers must not touch.
    bool smacker = false;

    ~BinkPlayer() {
        if (channel >= 0) {
            host_audio_stop(channel);
            dx_free_audio_channel(channel);
        }
        for (AVPacket *packet : video_packets)
            av_packet_free(&packet);
        av_frame_free(&frame);
        av_frame_free(&audio_frame);
        avcodec_free_context(&video);
        avcodec_free_context(&audio);
        avformat_close_input(&input);
        // Custom I/O survives close_input, including a failed open. FFmpeg
        // may replace the original buffer, so free the context's current one.
        if (io) {
            av_freep(&io->buffer);
            avio_context_free(&io);
        }
        if (file_fd >= 0)
            os_fd_close(file_fd);
    }
};
std::map<uint32_t, std::unique_ptr<BinkPlayer>> g_players;

BinkPlayer *player_for(uint32_t rec) {
    auto it = g_players.find(rec);
    return it == g_players.end() ? nullptr : it->second.get();
}

// Expose only the host-file window beginning at the guest's saved position.
// All callbacks use the player's reopened descriptor, never the guest's fd.
int read_file_window(void *opaque, uint8_t *buffer, int bytes) {
    auto &p = *static_cast<BinkPlayer *>(opaque);
    if (bytes <= 0)
        return AVERROR(EINVAL);
    size_t wanted = (size_t)std::min<int64_t>(bytes, p.file_length - p.file_position);
    if (!wanted)
        return AVERROR_EOF;
    if (p.memory_base) {
        const uint64_t at = uint64_t(p.memory_base) + uint64_t(p.file_position);
        if (at > UINT32_MAX || !gm_valid(uint32_t(at), uint32_t(wanted)))
            return AVERROR(EINVAL);
        std::memcpy(buffer, gm_ptr(uint32_t(at)), wanted);
        p.file_position += int64_t(wanted);
        return int(wanted);
    }
    int64_t got;
    do {
        got = os_fd_read(p.file_fd, buffer, wanted);
    } while (got < 0 && errno == EINTR);
    if (got < 0)
        return AVERROR(errno);
    if (!got)
        return AVERROR_EOF;
    p.file_position += got;
    return (int)got;
}

int64_t seek_file_window(void *opaque, int64_t offset, int whence) {
    auto &p = *static_cast<BinkPlayer *>(opaque);
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE)
        return p.file_length;
    int64_t base;
    switch (whence) {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = p.file_position;
        break;
    case SEEK_END:
        base = p.file_length;
        break;
    default:
        return AVERROR(EINVAL);
    }
    // Check the relative addition before computing a host offset; seeking
    // before the stream or beyond the host file must not escape the window.
    if (offset < -base || offset > p.file_length - base)
        return AVERROR(EINVAL);
    int64_t position = base + offset;
    if (!p.memory_base && os_fd_seek(p.file_fd, p.file_start + position, OS_SEEK_SET) < 0)
        return AVERROR(errno);
    p.file_position = position;
    return position;
}

// Byte zero is the handle's current offset, and AVSEEK_SIZE reports the rest
// of the host file. Bink's own header bounds its frames, so trailing archive
// data is harmless. The player owns every allocation even if open fails.
bool open_custom_io(BinkPlayer &p, const AVInputFormat *format = nullptr) {
    p.input = avformat_alloc_context();
    if (!p.input)
        return video_error("cannot allocate video input");
    constexpr int bytes = 64 * 1024;
    auto *buf = static_cast<uint8_t *>(av_malloc(bytes));
    if (!buf)
        return video_error("cannot allocate video I/O buffer");
    p.io = avio_alloc_context(buf, bytes, 0, &p, read_file_window, nullptr, seek_file_window);
    if (!p.io) {
        av_free(buf);
        return video_error("cannot allocate video I/O context");
    }
    p.input->pb = p.io;
    p.input->flags |= AVFMT_FLAG_CUSTOM_IO;
    const int rc = avformat_open_input(&p.input, nullptr, format, nullptr);
    return rc < 0 ? decoder_error("open input", rc) : true;
}
bool open_file_window(BinkPlayer &p, const std::string &path, int64_t offset,
                      const AVInputFormat *format = nullptr) {
    p.file_fd = os_fd_open(path.c_str(), OS_O_RDONLY);
    if (p.file_fd < 0)
        return decoder_error("open video file", AVERROR(errno));
    OsStat st{};
    if (os_fd_stat(p.file_fd, &st) < 0)
        return decoder_error("query video file size", AVERROR(errno));
    if (offset < 0 || st.size > INT64_MAX || (uint64_t)offset > st.size)
        return video_error("video file offset is outside the host file");
    if (os_fd_seek(p.file_fd, offset, OS_SEEK_SET) < 0)
        return decoder_error("seek video file", AVERROR(errno));
    p.file_start = offset;
    p.file_length = (int64_t)st.size - offset;
    p.file_bytes = uint32_t(std::min<int64_t>(p.file_length, UINT32_MAX));
    return open_custom_io(p, format);
}

// Legacy ports read duplicated count/counter pairs. The SDK instead uses
// +0x10 for the last decoded frame and +0x14 for the rate numerator.
void write_frame_count(uint32_t rec, const BinkPlayer &p) {
    write_record(rec, p);
    if (p.sdk) {
        wr32(rec + 0x1c, p.failed);
        wr32(rec + 0xdc, p.paused);
    }
}
bool copy_registered(BinkPlayer &p) {
    if (!p.registered || p.seeking)
        return true;
    if (!guest_span(p.registered, FRAMEBUFFERS_BYTES))
        return video_error("frame-buffer record is outside guest memory");
    const uint32_t slot = (p.current - 1) % p.sets;
    const auto first = slot * 4;
    // Check every destination before writing any plane. SDK chroma order is
    // cR then cB, the reverse of FFmpeg's U then V plane numbering.
    for (uint32_t i = 0; i < 4; ++i) {
        const auto &plane = p.planes[first + i];
        if (plane.address &&
            !guest_span(plane.address, uint64_t(plane.height - 1) * plane.pitch + plane.width))
            return video_error("registered plane is outside guest memory");
    }
    constexpr unsigned mapping[] = {0, 2, 1, 3};
    for (uint32_t i = 0; i < 4; ++i) {
        const auto &plane = p.planes[first + i];
        if (!plane.address)
            continue;
        const uint32_t width = i == 1 || i == 2 ? (p.width + 1) / 2 : p.width,
                       height = i == 1 || i == 2 ? (p.height + 1) / 2 : p.height;
        for (uint32_t y = 0; y < plane.height; ++y) {
            auto *dest = gm_ptr(plane.address + y * plane.pitch);
            std::memset(dest, i == 0 ? 16 : i == 3 ? 255 : 128, plane.width);
            if (y < height && p.frame->data[mapping[i]])
                std::memcpy(
                    dest, p.frame->data[mapping[i]] + ptrdiff_t(y) * p.frame->linesize[mapping[i]],
                    width);
        }
    }
    wr32(p.registered + 20, slot);
    return true;
}

bool open_decoder(AVFormatContext *input, int index, AVCodecContext **context) {
    const AVCodec *codec = avcodec_find_decoder(input->streams[index]->codecpar->codec_id);
    if (!codec)
        return video_error("decoder is unavailable");
    *context = avcodec_alloc_context3(codec);
    if (!*context)
        return video_error("cannot allocate decoder");
    int rc = avcodec_parameters_to_context(*context, input->streams[index]->codecpar);
    if (rc < 0)
        return decoder_error("copy codec parameters", rc);
    rc = avcodec_open2(*context, codec, nullptr);
    return rc < 0 ? decoder_error("open decoder", rc) : true;
}

// Bink audio is float PCM and Smacker audio is 8- or 16-bit integer PCM,
// packed or planar. Clamp floats before conversion so full-scale peaks and
// non-finite decoder output cannot overflow s16.
int16_t audio_sample(const AVFrame &f, int i, int ch, int channels) {
    const bool planar = av_sample_fmt_is_planar(AVSampleFormat(f.format));
    const uint8_t *data = f.extended_data[planar ? ch : 0];
    const int at = planar ? i : i * channels + ch;
    switch (f.format) {
    case AV_SAMPLE_FMT_U8:
    case AV_SAMPLE_FMT_U8P:
        return int16_t((data[at] - 128) * 256);
    case AV_SAMPLE_FMT_S16:
    case AV_SAMPLE_FMT_S16P:
        return reinterpret_cast<const int16_t *>(data)[at];
    default:
        float value = reinterpret_cast<const float *>(data)[at];
        if (!std::isfinite(value))
            value = 0;
        int sample = (int)std::lround(std::clamp(value, -1.0f, 1.0f) * 32768.0f);
        return (int16_t)std::clamp(sample, -32768, 32767);
    }
}
bool decode_audio(BinkPlayer &p, const AVPacket *packet) {
    int rc = avcodec_send_packet(p.audio, packet);
    if (rc < 0)
        return decoder_error("send audio packet", rc);
    while ((rc = avcodec_receive_frame(p.audio, p.audio_frame)) >= 0) {
        const AVFrame &f = *p.audio_frame;
        switch (f.format) {
        case AV_SAMPLE_FMT_FLT:
        case AV_SAMPLE_FMT_FLTP:
        case AV_SAMPLE_FMT_S16:
        case AV_SAMPLE_FMT_S16P:
        case AV_SAMPLE_FMT_U8:
        case AV_SAMPLE_FMT_U8P:
            break;
        default:
            return video_error("unsupported audio sample format (expected float or integer PCM)");
        }
        int channels = f.ch_layout.nb_channels;
        if (channels != p.audio->ch_layout.nb_channels || f.sample_rate != p.audio->sample_rate)
            return video_error("audio format changed during playback");
        if (!p.audio_unavailable && !p.seeking) {
            for (int i = 0; i < f.nb_samples; ++i)
                for (int ch = 0; ch < channels; ++ch)
                    p.pending.push_back(audio_sample(f, i, ch, channels));
        }
        av_frame_unref(p.audio_frame);
    }
    return rc == AVERROR(EAGAIN) || rc == AVERROR_EOF || decoder_error("receive audio frame", rc);
}

// Demux one packet, retaining video for DoFrame and decoding audio for the
// refill queue. EOF drains the audio decoder once; video drains in DoFrame.
bool read_packet(BinkPlayer &p) {
    if (p.eof)
        return true;
    AVPacket *packet = av_packet_alloc();
    if (!packet)
        return video_error("cannot allocate packet");
    int rc = av_read_frame(p.input, packet);
    if (rc < 0) {
        av_packet_free(&packet);
        if (rc != AVERROR_EOF)
            return decoder_error("read packet", rc);
        p.eof = true;
        return !p.audio || decode_audio(p, nullptr);
    }
    if (packet->stream_index == p.video_index) {
        p.video_packets.push_back(packet);
        return true;
    }
    bool ok = packet->stream_index != p.audio_index || decode_audio(p, packet);
    av_packet_free(&packet);
    return ok;
}

void BinkOpen(X86 *c) {
    set_eax(c, 0);
    g_error[0] = 0;
    uint32_t name = arg(c, 0), flags = arg(c, 1);
    if (!check_open_flags(flags))
        return;
    auto p = std::make_unique<BinkPlayer>();
    p->flags = flags;
    std::string guest;
    if (flags & BINK_FROM_MEMORY) {
        uint32_t bytes;
        if (!memory_span(name, bytes))
            return;
        p->memory_base = name;
        p->file_length = bytes;
        p->file_bytes = bytes;
        if (!open_custom_io(*p))
            return;
        guest = "<guest memory>";
    } else if (flags & BINK_FILE_HANDLE) {
        std::string path;
        int64_t offset;
        if (!win32_file_handle_position(name, &path, &offset)) {
            video_error("invalid video file handle");
            return;
        }
        if (!open_file_window(*p, path, offset))
            return;
        guest = win32_guest_path(path);
        LOGV("bink: file handle %08x at offset %lld", name, (long long)offset);
    } else {
        if (!name || !gm_valid(name, 1)) {
            video_error("invalid video filename");
            return;
        }
        guest = gm_str(name);
        std::string path = win32_host_path_op(guest, WIN32_FILE_READ);
        if (path.empty()) {
            video_error("cannot resolve video filename");
            return;
        }
        int rc = avformat_open_input(&p->input, path.c_str(), nullptr, nullptr);
        if (rc < 0) {
            decoder_error("open input", rc);
            return;
        }
        OsStat st{};
        if (os_stat(path.c_str(), &st) == 0)
            p->file_bytes = uint32_t(std::min<uint64_t>(st.size, UINT32_MAX));
    }
    int rc = avformat_find_stream_info(p->input, nullptr);
    if (rc < 0) {
        decoder_error("find stream info", rc);
        return;
    }
    for (unsigned i = 0; i < p->input->nb_streams; ++i) {
        AVMediaType type = p->input->streams[i]->codecpar->codec_type;
        if (type == AVMEDIA_TYPE_VIDEO && p->video_index < 0)
            p->video_index = (int)i;
        if (type == AVMEDIA_TYPE_AUDIO && p->audio_index < 0)
            p->audio_index = (int)i;
    }
    if (p->video_index < 0) {
        video_error("input has no video stream");
        return;
    }
    if (!open_decoder(p->input, p->video_index, &p->video) ||
        (p->audio_index >= 0 && !open_decoder(p->input, p->audio_index, &p->audio)))
        return;
    AVStream *stream = p->input->streams[p->video_index];
    p->fps = stream->avg_frame_rate;
    if (p->fps.num <= 0 || p->fps.den <= 0)
        p->fps = stream->r_frame_rate;
    if (p->fps.num <= 0 || p->fps.den <= 0 || p->video->width <= 0 || p->video->height <= 0) {
        video_error("invalid video dimensions or frame rate");
        return;
    }
    if (p->video->width > 16384 || p->video->height > 16384) {
        video_error("video dimensions exceed the supported limit");
        return;
    }
    p->width = uint32_t(p->video->width);
    p->height = uint32_t(p->video->height);
    p->fps_num = uint32_t(p->fps.num);
    p->fps_den = uint32_t(p->fps.den);
    int64_t count = stream->nb_frames;
    if (count <= 0 && stream->duration > 0)
        count = av_rescale_q(stream->duration, stream->time_base, av_inv_q(p->fps));
    if (count <= 0 && p->input->duration > 0)
        count = av_rescale_q(p->input->duration, AVRational{1, AV_TIME_BASE}, av_inv_q(p->fps));
    if (count <= 0 || count > UINT32_MAX) {
        video_error("invalid video frame count");
        return;
    }
    // The shared guest clock wraps in 32-bit milliseconds. This also keeps
    // frame/rational products within uint64_t in seek and statistics records.
    if ((long double)count * 1000 * p->fps.den / p->fps.num > UINT32_MAX) {
        video_error("video duration exceeds the guest clock range");
        return;
    }
    if (p->audio && (p->audio->sample_rate <= 0 || p->audio->ch_layout.nb_channels < 1 ||
                     p->audio->ch_layout.nb_channels > 2)) {
        video_error("unsupported audio rate or channel count");
        return;
    }
    p->frame = av_frame_alloc();
    p->audio_frame = av_frame_alloc();
    if (!p->frame || !p->audio_frame) {
        video_error("cannot allocate decoded frames");
        return;
    }
    uint32_t rec = heap_alloc(BINK_RECORD_BYTES, true, 16);
    if (!rec) {
        video_error("cannot allocate video record");
        return;
    }
    memset(g_mem + rec, 0, BINK_RECORD_BYTES);
    wr32(rec, (uint32_t)p->video->width);
    wr32(rec + 4, (uint32_t)p->video->height);
    p->count = (uint32_t)count;
    p->t0 = host_millis();
    write_frame_count(rec, *p);
    LOGW("bink: open \"%s\" -> %dx%d, %u frames, %d/%d fps, record %08x", guest.c_str(),
         p->video->width, p->video->height, p->count, p->fps.num, p->fps.den, rec);
    g_players.emplace(rec, std::move(p));
    set_eax(c, rec);
}

// Start with PCM, convert the shared channel to a stream, then append until
// a second is queued. Refused chunks stay pending for the next service call.
void service_audio(uint32_t rec, BinkPlayer &p) {
    if (p.paused || !p.audio || p.failed || p.audio_unavailable || p.seeking)
        return;
    uint32_t block = (uint32_t)p.audio->ch_layout.nb_channels * 2;
    uint32_t ahead = (uint32_t)p.audio->sample_rate * block;
    while (!p.audio_started || host_audio_queued_bytes(p.channel) < ahead) {
        if (p.pending_pos == p.pending.size()) {
            p.pending.clear();
            p.pending_pos = 0;
            while (p.pending.empty() && !p.eof && !p.failed)
                p.failed = !read_packet(p);
            if (p.failed || p.pending.empty())
                break;
        }
        uint32_t bytes = (uint32_t)(p.pending.size() - p.pending_pos) * 2;
        if (!p.audio_started) {
            p.channel = dx_alloc_audio_channel();
            if (p.channel >= 0) {
                HostAudioPlay play{};
                play.channel = p.channel;
                play.pcm = p.pending.data() + p.pending_pos;
                play.bytes = bytes;
                play.sample_rate = p.audio->sample_rate;
                play.channels = p.audio->ch_layout.nb_channels;
                play.bits = 16;
                host_audio_play(&play);
                p.audio_started = host_audio_stream(p.channel) >= 0;
            }
            if (!p.audio_started) {
                if (p.channel >= 0) {
                    host_audio_stop(p.channel);
                    dx_free_audio_channel(p.channel);
                    p.channel = -1;
                }
                LOGW("bink: host audio streaming unavailable");
                p.audio_unavailable = true;
                p.pending.clear();
                p.pending_pos = 0;
                break;
            }
            p.pending_pos += bytes / 2;
        } else {
            bytes = std::min(bytes, ahead - host_audio_queued_bytes(p.channel));
            bytes -= bytes % block;
            if (!bytes)
                break;
            int32_t taken = host_audio_queue(p.channel, p.pending.data() + p.pending_pos, bytes);
            if (taken <= 0)
                break;
            p.pending_pos += (uint32_t)taken / 2;
        }
    }
    if (p.failed && !p.smacker) {
        p.current = p.count;
        write_frame_count(rec, p);
    }
}

// Decode exactly one visible frame. Audio prefetch may already have retained
// its compressed packet, but never changes the guest frame counter.
void BinkDoFrame(X86 *c) {
    set_eax(c, 0);
    uint32_t rec = arg(c, 0);
    BinkPlayer *p = player_for(rec);
    if (!p || p->failed)
        return;
    if (p->have_frame && p->last == p->current)
        return;
    // Some guests only react to keys/clicks inside the video loop. Finish
    // its record so the outer message loop can handle the pending close.
    if (host_close_requested()) {
        p->current = p->count;
        write_frame_count(rec, *p);
        return;
    }
    p->have_frame = false;
    for (;;) {
        int rc = avcodec_receive_frame(p->video, p->frame);
        if (rc >= 0) {
            if (p->frame->format != AV_PIX_FMT_YUV420P && p->frame->format != AV_PIX_FMT_YUVA420P) {
                p->failed = !video_error("unsupported video pixel format (expected YUV420P)");
                break;
            }
            if (p->frame->width != p->video->width || p->frame->height != p->video->height) {
                p->failed = !video_error("video dimensions changed during playback");
                break;
            }
            p->have_frame = true;
            p->last = p->current;
            ++p->decoded;
            if (!copy_registered(*p)) {
                p->failed = true;
                break;
            }
            write_frame_count(rec, *p);
            service_audio(rec, *p);
            return;
        }
        if (rc != AVERROR(EAGAIN)) {
            p->failed = !decoder_error("receive video frame", rc);
            break;
        }
        while (p->video_packets.empty() && !p->eof && !p->failed)
            p->failed = !read_packet(*p);
        if (p->failed)
            break;
        AVPacket *packet = nullptr;
        if (!p->video_packets.empty()) {
            packet = p->video_packets.front();
            p->video_packets.pop_front();
        } else if (p->flushed) {
            p->failed = !video_error("video ended before its frame count");
            break;
        } else {
            p->flushed = true;
        }
        rc = avcodec_send_packet(p->video, packet);
        av_packet_free(&packet);
        if (rc < 0) {
            p->failed = !decoder_error("send video packet", rc);
            break;
        }
    }
    // Let a guest leave its playback loop after a fatal decoder error.
    p->current = p->count;
    write_frame_count(rec, *p);
}

void BinkNextFrame(X86 *c) {
    uint32_t rec = arg(c, 0);
    if (BinkPlayer *p = player_for(rec)) {
        if (p->current <= p->count && p->last != p->current && !p->failed) {
            const bool seeking = p->seeking;
            p->seeking = true;
            BinkDoFrame(c);
            p->seeking = seeking;
            ++p->skipped;
        }
        if (host_close_requested())
            p->current = p->count;
        else if (p->current < UINT32_MAX)
            ++p->current;
        write_frame_count(rec, *p);
        service_audio(rec, *p);
    }
    set_eax(c, 0);
}

// The SDK stores eight {x, y, width, height} rectangles at +0x34 and their
// count at +0xb4. A decoded frame dirties the whole image; before decode,
// clear the count so the guest never blits an uninitialised frame.
void BinkGetRects(X86 *c) {
    set_eax(c, 0);
    uint32_t rec = arg(c, 0);
    BinkPlayer *p = player_for(rec);
    if (!p)
        return;
    uint32_t count = p->have_frame ? 1 : 0;
    if (count) {
        wr32(rec + 0x34, 0);
        wr32(rec + 0x38, 0);
        wr32(rec + 0x3c, (uint32_t)p->frame->width);
        wr32(rec + 0x40, (uint32_t)p->frame->height);
    }
    wr32(rec + 0xb4, count);
    set_eax(c, count);
}

// Shift the playback origin by the time spent paused, preserving the time
// remaining until the next frame. Repeated pause/resume calls are harmless;
// unsigned subtraction also handles the host's millisecond counter wrapping.
void BinkPause(X86 *c) {
    if (BinkPlayer *p = player_for(arg(c, 0))) {
        if (arg(c, 1)) {
            if (!p->paused) {
                p->paused_at = host_millis();
                p->paused = true;
            }
        } else if (p->paused) {
            p->t0 += host_millis() - p->paused_at;
            p->paused = false;
        }
        write_frame_count(arg(c, 0), *p);
    }
    set_eax(c, 0);
}

// The guest copies frame N after NextFrame changes the counter to N+1.
// The wait ends at that counter's boundary using host time, never a guest
// rendering clock; unsigned subtraction also handles host_millis wrapping.
void BinkWait(X86 *c) {
    uint32_t rec = arg(c, 0);
    BinkPlayer *p = player_for(rec);
    if (p)
        service_audio(rec, *p);
    uint32_t wait = 0;
    if (p && !p->failed && !host_close_requested()) {
        // The ABI's millisecond expression truncates, rather than rounding.
        int64_t due =
            av_rescale_rnd((int64_t)(p->current - 1) * 1000, p->fps.den, p->fps.num, AV_ROUND_DOWN);
        wait = p->paused || (uint32_t)(host_millis() - p->t0) < (uint64_t)due;
    }
    set_eax(c, wait);
}

void BinkService(X86 *c) {
    set_eax(c, 0);
    uint32_t rec = arg(c, 0);
    if (BinkPlayer *p = player_for(rec))
        service_audio(rec, *p);
}

// Validate the entire destination rectangle before writing any row, using
// wide arithmetic so a guest offset or pitch cannot wrap into valid memory.
void BinkCopyToBuffer(X86 *c) {
    set_eax(c, 0);
    BinkPlayer *p = player_for(arg(c, 0));
    if (!p || !p->have_frame || p->failed)
        return;
    uint32_t type = arg(c, 6) & 0xff;
    if (type != VIDEO_RGB565 && type != VIDEO_RGB555 && type != VIDEO_XRGB8888)
        return;
    uint64_t bpp = type == VIDEO_XRGB8888 ? 4 : 2;
    uint64_t pitch = arg(c, 2), xbytes = (uint64_t)arg(c, 4) * bpp;
    uint64_t rows = std::min(arg(c, 3), (uint32_t)p->frame->height);
    uint64_t row_bytes = (uint64_t)p->frame->width * bpp;
    if (!rows)
        return;
    uint64_t start = (uint64_t)arg(c, 1) + (uint64_t)arg(c, 5) * pitch + xbytes;
    uint64_t span = (rows - 1) * pitch + row_bytes;
    if (!arg(c, 1) || xbytes + row_bytes > pitch || start > UINT32_MAX || span > UINT32_MAX ||
        !gm_valid((uint32_t)start, (uint32_t)span)) {
        video_error("copy destination is outside guest memory or pitch");
        return;
    }
    for (uint32_t row = 0; row < rows; ++row)
        video_frame_convert_row(g_mem + start + row * pitch,
                                p->frame->data[0] + (ptrdiff_t)row * p->frame->linesize[0],
                                p->frame->data[1] + (ptrdiff_t)(row / 2) * p->frame->linesize[1],
                                p->frame->data[2] + (ptrdiff_t)(row / 2) * p->frame->linesize[2],
                                (uint32_t)p->frame->width, (VideoSurfaceType)type);
}

void BinkClose(X86 *c) {
    uint32_t rec = arg(c, 0);
    if (g_players.erase(rec))
        heap_free(rec);
    set_eax(c, 0);
}
void BinkGoto(X86 *c) {
    const uint32_t rec = arg(c, 0), target = arg(c, 1);
    auto *p = player_for(rec);
    if (!p)
        return;
    if (!target || target > p->count) {
        video_error("seek target is outside the video");
        return;
    }
    const int rc = av_seek_frame(p->input, p->video_index,
                                 p->input->streams[p->video_index]->start_time == AV_NOPTS_VALUE
                                     ? 0
                                     : p->input->streams[p->video_index]->start_time,
                                 AVSEEK_FLAG_BACKWARD);
    if (rc < 0) {
        decoder_error("rewind video", rc);
        return;
    }
    for (auto *packet : p->video_packets)
        av_packet_free(&packet);
    p->video_packets.clear();
    avcodec_flush_buffers(p->video);
    if (p->audio)
        avcodec_flush_buffers(p->audio);
    p->pending.clear();
    p->pending_pos = 0;
    if (p->channel >= 0) {
        host_audio_stop(p->channel);
        dx_free_audio_channel(p->channel);
        p->channel = -1;
    }
    p->audio_started = false;
    p->audio_unavailable = false;
    p->eof = p->flushed = p->failed = p->have_frame = false;
    p->current = 1;
    p->last = 0;
    p->seeking = true;
    while (p->current < target && !p->failed) {
        BinkDoFrame(c);
        if (!p->failed)
            ++p->current;
    }
    p->seeking = false;
    p->have_frame = false;
    const uint64_t due = uint64_t(p->current - 1) * 1000 * p->fps_den / p->fps_num;
    p->t0 = host_millis() - uint32_t(due);
    if (p->paused)
        p->paused_at = host_millis();
    write_frame_count(rec, *p);
}

// Smacker. The SDK hands the guest a struct it reads directly: the file
// header's first 0x68 bytes (with the rate field turned into milliseconds per
// frame), NewPalette at +0x68, 256 RGB triplets at +0x6c, the 0-based
// FrameNum at +0x374 and the last dirty rectangle at +0x380. A game reads
// NewPalette before it calls DoFrame, so the frame is decoded when it is
// reached (Open, NextFrame, Goto) and DoFrame only converts it.
constexpr uint32_t SMACK_STRUCT_BYTES = 0x400, SMACK_HEADER_BYTES = 0x68;
constexpr uint32_t SMACK_NEW_PALETTE = 0x68, SMACK_PALETTE = 0x6c, SMACK_FRAME_NUM = 0x374,
                   SMACK_LAST_RECT = 0x380, SMACK_OPEN_FLAGS = 0x390;
constexpr uint32_t SMACK_FILE_HANDLE = 0x1000, SMACK_TRACK1 = 0x2000;
constexpr uint32_t SMACK_Y_INTERLACE = 0x100000, SMACK_Y_DOUBLE = 0x200000;
constexpr uint32_t SMACK_BUFFER_REVERSED = 1, SMACK_BUFFER_16 = 0x80000000,
                   SMACK_BUFFER_565 = 0x40000000;
// The file header's own scaling flags, which open flags may override.
constexpr uint32_t SMACK_FILE_Y_INTERLACE = 2, SMACK_FILE_Y_DOUBLE = 4;

struct SmackPlayer : BinkPlayer {
    uint32_t us_per_frame = 100000;
    bool y_double = false, y_interlace = false, rect_pending = false;
    // The SmackToBuffer destination: guest address, position, pitch, row count.
    uint32_t dest = 0, left = 0, top = 0, pitch = 0, dest_height = 0, dest_flags = 0;
};
std::map<uint32_t, std::unique_ptr<SmackPlayer>> g_smackers;

uint32_t rd32le(const uint8_t *bytes) {
    return uint32_t(bytes[0]) | uint32_t(bytes[1]) << 8 | uint32_t(bytes[2]) << 16 |
           uint32_t(bytes[3]) << 24;
}

SmackPlayer *smacker_for(uint32_t smk) {
    auto it = g_smackers.find(smk);
    return it == g_smackers.end() ? nullptr : it->second.get();
}

// The header is read through a separate descriptor so the decoder's window
// still begins at the guest handle's position.
bool read_smack_header(const std::string &path, int64_t offset, uint8_t *header) {
    const int fd = os_fd_open(path.c_str(), OS_O_RDONLY);
    if (fd < 0)
        return decoder_error("open video file", AVERROR(errno));
    int64_t got = -1;
    if (os_fd_seek(fd, offset, OS_SEEK_SET) >= 0)
        got = os_fd_read(fd, header, SMACK_HEADER_BYTES);
    os_fd_close(fd);
    if (got != SMACK_HEADER_BYTES)
        return video_error("Smacker header is truncated");
    if (std::memcmp(header, "SMK2", 4) && std::memcmp(header, "SMK4", 4))
        return video_error("not a Smacker file");
    return true;
}

uint32_t smack_height(const SmackPlayer &p) {
    return p.height * (p.y_double || p.y_interlace ? 2 : 1);
}

// When a frame is due, in milliseconds after the film's clock started.
uint32_t smack_due(const SmackPlayer &p, uint32_t frame) {
    return uint32_t(std::min<uint64_t>(uint64_t(frame) * p.us_per_frame / 1000, UINT32_MAX));
}

// Decode the next frame. The demuxer puts the frame's full palette in front
// of every video packet, after a flag byte whose low bit marks a change.
bool smack_read_frame(SmackPlayer &p, bool &new_palette) {
    while (p.video_packets.empty() && !p.eof)
        if (!read_packet(p))
            return false;
    if (p.video_packets.empty())
        return video_error("video ended before its frame count");
    AVPacket *packet = p.video_packets.front();
    p.video_packets.pop_front();
    new_palette = packet->size > 0 && (packet->data[0] & 1);
    int rc = avcodec_send_packet(p.video, packet);
    av_packet_free(&packet);
    if (rc < 0)
        return decoder_error("send video packet", rc);
    rc = avcodec_receive_frame(p.video, p.frame);
    if (rc < 0)
        return decoder_error("receive video frame", rc);
    if (p.frame->format != AV_PIX_FMT_PAL8)
        return video_error("unsupported video pixel format (expected PAL8)");
    if (p.frame->width != p.video->width || p.frame->height != p.video->height)
        return video_error("video dimensions changed during playback");
    p.have_frame = true;
    return true;
}

void smack_publish(uint32_t smk, const SmackPlayer &p, bool new_palette) {
    if (p.have_frame) {
        const auto *palette = reinterpret_cast<const uint32_t *>(p.frame->data[1]);
        uint8_t *out = gm_ptr(smk + SMACK_PALETTE);
        for (int i = 0; i < 256; ++i) {
            out[i * 3] = uint8_t(palette[i] >> 16);
            out[i * 3 + 1] = uint8_t(palette[i] >> 8);
            out[i * 3 + 2] = uint8_t(palette[i]);
        }
    }
    wr32(smk + SMACK_NEW_PALETTE, new_palette);
    wr32(smk + SMACK_FRAME_NUM, p.current);
}

// A failed or closed-down film reports its last frame, which is how a game's
// playback loop recognises the end.
void smack_finish(uint32_t smk, SmackPlayer &p) {
    p.failed = true;
    p.current = p.count - 1;
    wr32(smk + SMACK_FRAME_NUM, p.current);
}

// Rewind to the first frame and decode forward to the target. The skipped
// frames' sound is kept: Smacker front-loads a track into its first frames,
// so dropping it would lose up to a second of a looping film's audio.
bool smack_seek(uint32_t smk, SmackPlayer &p, uint32_t target) {
    const int rc = av_seek_frame(p.input, p.video_index, 0, AVSEEK_FLAG_BACKWARD);
    if (rc < 0)
        return decoder_error("rewind video", rc);
    for (auto *packet : p.video_packets)
        av_packet_free(&packet);
    p.video_packets.clear();
    avcodec_flush_buffers(p.video);
    if (p.audio)
        avcodec_flush_buffers(p.audio);
    p.pending.clear();
    p.pending_pos = 0;
    if (p.channel >= 0) {
        host_audio_stop(p.channel);
        dx_free_audio_channel(p.channel);
        p.channel = -1;
    }
    p.audio_started = false;
    p.audio_unavailable = false;
    p.eof = p.failed = p.have_frame = p.rect_pending = false;
    bool new_palette = false, changed = false;
    for (uint32_t frame = 0; frame <= target; ++frame) {
        if (!smack_read_frame(p, changed))
            return false;
        new_palette |= changed;
    }
    p.current = target;
    p.t0 = host_millis() - smack_due(p, target);
    smack_publish(smk, p, new_palette);
    return true;
}

// Convert the decoded frame into the SmackToBuffer destination: palette
// indices, or RGB555/565 when the destination asks for 16-bit pixels. Every
// destination row is validated before any is written.
bool smack_draw(SmackPlayer &p) {
    const uint64_t bpp = (p.dest_flags & SMACK_BUFFER_16) ? 2 : 1;
    const uint64_t rows = smack_height(p), row_bytes = uint64_t(p.width) * bpp;
    if (!p.dest || uint64_t(p.top) + rows > p.dest_height ||
        uint64_t(p.left) * bpp + row_bytes > p.pitch)
        return video_error("Smacker destination is smaller than the frame");
    const bool reversed = p.dest_flags & SMACK_BUFFER_REVERSED;
    const uint64_t first = reversed ? p.dest_height - p.top - rows : p.top;
    const uint64_t start = p.dest + first * p.pitch + uint64_t(p.left) * bpp;
    const uint64_t span = (rows - 1) * p.pitch + row_bytes;
    if (start > UINT32_MAX || span > UINT32_MAX || !gm_valid(uint32_t(start), uint32_t(span)))
        return video_error("Smacker destination is outside guest memory");
    uint16_t colours[256];
    if (bpp == 2) {
        const auto *palette = reinterpret_cast<const uint32_t *>(p.frame->data[1]);
        const bool rgb565 = p.dest_flags & SMACK_BUFFER_565;
        for (int i = 0; i < 256; ++i) {
            const uint32_t r = (palette[i] >> 16) & 0xff, g = (palette[i] >> 8) & 0xff,
                           b = palette[i] & 0xff;
            colours[i] = uint16_t(rgb565 ? (r >> 3) << 11 | (g >> 2) << 5 | b >> 3
                                         : (r >> 3) << 10 | (g >> 3) << 5 | b >> 3);
        }
    }
    for (uint64_t row = 0; row < rows; ++row) {
        // Interlaced films leave every second row as it was.
        if (p.y_interlace && (row & 1))
            continue;
        const uint64_t source = p.y_double || p.y_interlace ? row / 2 : row;
        const uint8_t *in = p.frame->data[0] + ptrdiff_t(source) * p.frame->linesize[0];
        uint8_t *out = g_mem + start + (reversed ? rows - 1 - row : row) * p.pitch;
        if (bpp == 1) {
            std::memcpy(out, in, p.width);
            continue;
        }
        for (uint32_t x = 0; x < p.width; ++x) {
            out[x * 2] = uint8_t(colours[in[x]]);
            out[x * 2 + 1] = uint8_t(colours[in[x]] >> 8);
        }
    }
    return true;
}

void SmackOpen(X86 *c) {
    set_eax(c, 0);
    g_error[0] = 0;
    const uint32_t name = arg(c, 0), flags = arg(c, 1);
    std::string path, guest;
    int64_t offset = 0;
    if (flags & SMACK_FILE_HANDLE) {
        if (!win32_file_handle_position(name, &path, &offset)) {
            video_error("invalid video file handle");
            return;
        }
        guest = win32_guest_path(path);
    } else {
        if (!name || !gm_valid(name, 1)) {
            video_error("invalid video filename");
            return;
        }
        guest = gm_str(name);
        path = win32_host_path_op(guest, WIN32_FILE_READ);
        if (path.empty()) {
            video_error("cannot resolve video filename");
            return;
        }
    }
    uint8_t header[SMACK_HEADER_BYTES];
    if (!read_smack_header(path, offset, header))
        return;
    auto p = std::make_unique<SmackPlayer>();
    p->smacker = true;
    p->flags = flags;
    if (!open_file_window(*p, path, offset, av_find_input_format("smk")))
        return;
    // The demuxer numbers audio streams in track order, skipping absent
    // tracks. Play the first track the open flags ask for; discard the rest.
    int track_stream = 0;
    for (uint32_t track = 0; track < 7; ++track) {
        if (!(rd32le(header + 0x48 + track * 4) & 0xffffff))
            continue;
        const int index = 1 + track_stream++;
        if (index >= int(p->input->nb_streams))
            break;
        if (p->audio_index < 0 && (flags & (SMACK_TRACK1 << track)))
            p->audio_index = index;
        else
            p->input->streams[index]->discard = AVDISCARD_ALL;
    }
    p->video_index = 0;
    if (!p->input->nb_streams || p->input->streams[0]->codecpar->codec_type != AVMEDIA_TYPE_VIDEO) {
        video_error("input has no video stream");
        return;
    }
    if (!open_decoder(p->input, p->video_index, &p->video) ||
        (p->audio_index >= 0 && !open_decoder(p->input, p->audio_index, &p->audio)))
        return;
    if (p->audio && (p->audio->sample_rate <= 0 || p->audio->ch_layout.nb_channels < 1 ||
                     p->audio->ch_layout.nb_channels > 2)) {
        video_error("unsupported audio rate or channel count");
        return;
    }
    p->width = rd32le(header + 4);
    p->height = rd32le(header + 8);
    p->count = rd32le(header + 12);
    if (!p->width || !p->height || p->width > 16384 || p->height > 8192 || !p->count) {
        video_error("invalid video dimensions or frame count");
        return;
    }
    // The rate field is milliseconds per frame when positive, tens of
    // microseconds when negative, and 10 frames a second when zero.
    const int32_t rate = int32_t(rd32le(header + 16));
    p->us_per_frame = rate > 0   ? uint32_t(rate) * 1000
                      : rate < 0 ? uint32_t(-int64_t(rate)) * 10
                                 : 100000;
    const uint32_t file_flags = rd32le(header + 20),
                   scale = flags & (SMACK_Y_INTERLACE | SMACK_Y_DOUBLE);
    if (scale == (SMACK_Y_INTERLACE | SMACK_Y_DOUBLE)) {
        // Both bits together ask for the file's rows unscaled.
    } else if (scale) {
        p->y_interlace = scale == SMACK_Y_INTERLACE;
        p->y_double = scale == SMACK_Y_DOUBLE;
    } else {
        p->y_interlace = file_flags & SMACK_FILE_Y_INTERLACE;
        p->y_double = !p->y_interlace && (file_flags & SMACK_FILE_Y_DOUBLE);
    }
    p->frame = av_frame_alloc();
    p->audio_frame = av_frame_alloc();
    if (!p->frame || !p->audio_frame) {
        video_error("cannot allocate decoded frames");
        return;
    }
    bool new_palette = false;
    if (!smack_read_frame(*p, new_palette))
        return;
    const uint32_t smk = heap_alloc(SMACK_STRUCT_BYTES, true, 16);
    if (!smk) {
        video_error("cannot allocate video record");
        return;
    }
    std::memset(g_mem + smk, 0, SMACK_STRUCT_BYTES);
    std::memcpy(g_mem + smk, header, SMACK_HEADER_BYTES);
    wr32(smk + 8, smack_height(*p));
    wr32(smk + 16, p->us_per_frame / 1000);
    wr32(smk + SMACK_OPEN_FLAGS, flags);
    p->current = 0;
    p->t0 = host_millis();
    smack_publish(smk, *p, true);
    LOGW("smack: open \"%s\" -> %ux%u, %u frames, %u us/frame, audio %s, struct %08x",
         guest.c_str(), p->width, smack_height(*p), p->count, p->us_per_frame,
         p->audio ? "on" : "none", smk);
    g_smackers.emplace(smk, std::move(p));
    set_eax(c, smk);
}

void SmackToBuffer(X86 *c) {
    set_eax(c, 0);
    if (SmackPlayer *p = smacker_for(arg(c, 0))) {
        p->left = arg(c, 1);
        p->top = arg(c, 2);
        p->pitch = arg(c, 3);
        p->dest_height = arg(c, 4);
        p->dest = arg(c, 5);
        p->dest_flags = arg(c, 6);
    }
}

// The whole frame is redrawn, so a decoded frame dirties one rectangle.
void SmackDoFrame(X86 *c) {
    set_eax(c, 0);
    const uint32_t smk = arg(c, 0);
    SmackPlayer *p = smacker_for(smk);
    if (!p)
        return;
    if (host_close_requested()) {
        smack_finish(smk, *p);
        return;
    }
    if (p->have_frame && !p->failed) {
        if (!smack_draw(*p)) {
            smack_finish(smk, *p);
            return;
        }
        wr32(smk + SMACK_LAST_RECT, 0);
        wr32(smk + SMACK_LAST_RECT + 4, 0);
        wr32(smk + SMACK_LAST_RECT + 8, p->width);
        wr32(smk + SMACK_LAST_RECT + 12, smack_height(*p));
        p->rect_pending = true;
    }
    service_audio(smk, *p);
}

// Each call hands out one dirty rectangle in LastRect and returns 1, then 0.
void SmackToBufferRect(X86 *c) {
    SmackPlayer *p = smacker_for(arg(c, 0));
    set_eax(c, p && p->rect_pending);
    if (p)
        p->rect_pending = false;
}

// Past the last frame the SDK wraps to the first.
void SmackNextFrame(X86 *c) {
    set_eax(c, 0);
    const uint32_t smk = arg(c, 0);
    SmackPlayer *p = smacker_for(smk);
    if (!p || p->failed)
        return;
    if (host_close_requested()) {
        smack_finish(smk, *p);
        return;
    }
    bool ok, new_palette = false;
    if (p->current + 1 >= p->count) {
        ok = smack_seek(smk, *p, 0);
    } else {
        ++p->current;
        ok = smack_read_frame(*p, new_palette);
        if (ok)
            smack_publish(smk, *p, new_palette);
    }
    if (!ok)
        smack_finish(smk, *p);
    else
        service_audio(smk, *p);
}

void SmackGoto(X86 *c) {
    set_eax(c, 0);
    const uint32_t smk = arg(c, 0), target = arg(c, 1);
    SmackPlayer *p = smacker_for(smk);
    if (!p)
        return;
    if (target >= p->count) {
        video_error("seek target is outside the video");
        return;
    }
    if (!smack_seek(smk, *p, target))
        smack_finish(smk, *p);
}

// Nonzero while the current frame's time has not come yet.
void SmackWait(X86 *c) {
    const uint32_t smk = arg(c, 0);
    SmackPlayer *p = smacker_for(smk);
    if (p)
        service_audio(smk, *p);
    set_eax(c, p && !p->failed && !host_close_requested() &&
                   host_millis() - p->t0 < smack_due(*p, p->current));
}

// Sound off stops the channel and drops what it had queued; audio decoded
// meanwhile is kept, and plays when sound comes back on.
void SmackSoundOnOff(X86 *c) {
    set_eax(c, 0);
    SmackPlayer *p = smacker_for(arg(c, 0));
    if (!p || !p->audio)
        return;
    const bool on = arg(c, 1) != 0;
    if (!on && !p->paused) {
        if (p->channel >= 0) {
            host_audio_stop(p->channel);
            dx_free_audio_channel(p->channel);
            p->channel = -1;
        }
        p->audio_started = false;
    }
    p->paused = !on;
    set_eax(c, 1);
}

void SmackClose(X86 *c) {
    const uint32_t smk = arg(c, 0);
    if (g_smackers.erase(smk))
        heap_free(smk);
    set_eax(c, 0);
}
#else
// A finished record makes a guest continue past cinematics on builds without
// FFmpeg. It is a successful skip, so GetError remains an empty string.
void BinkOpen(X86 *c) {
    set_eax(c, 0);
    g_error[0] = 0;
    uint32_t name = arg(c, 0), flags = arg(c, 1);
    if (!check_open_flags(flags))
        return;
    uint32_t length = 0;
    if ((flags & BINK_FROM_MEMORY) && !memory_span(name, length))
        return;
    if ((flags & BINK_FILE_HANDLE) && !win32_file_handle_position(name, nullptr, nullptr)) {
        video_error("invalid video file handle");
        return;
    }
    uint32_t rec = heap_alloc(BINK_RECORD_BYTES, true, 16);
    if (rec) {
        Record state;
        state.current = 0;
        state.width = (flags & BINK_FROM_MEMORY) ? rd32(name + 20) : 640;
        state.height = (flags & BINK_FROM_MEMORY) ? rd32(name + 24) : 480;
        state.flags = flags;
        state.file_bytes = length;
        state.t0 = host_millis();
        if (!state.width || !state.height || state.width > 16384 || state.height > 16384) {
            heap_free(rec);
            video_error("invalid video dimensions");
            return;
        }
        if (flags & BINK_FROM_MEMORY) {
            state.fps_num = rd32(name + 28);
            state.fps_den = rd32(name + 32);
            if (!state.fps_num || !state.fps_den) {
                heap_free(rec);
                video_error("invalid video frame rate");
                return;
            }
        }
        fallback_records.emplace(rec, state);
        memset(g_mem + rec, 0, BINK_RECORD_BYTES);
        write_record(rec, state);
        if (flags & BINK_FILE_HANDLE)
            LOGV("bink: open handle %08x -> finished video record %08x (no decoder)", name, rec);
        else if (!(flags & BINK_FROM_MEMORY))
            LOGV("bink: open \"%s\" -> finished video record %08x (no decoder)",
                 gm_str(name).c_str(), rec);
    } else {
        video_error("cannot allocate video record");
    }
    set_eax(c, rec);
}
void BinkClose(X86 *c) {
    if (fallback_records.erase(arg(c, 0)))
        heap_free(arg(c, 0));
    set_eax(c, 0);
}
void BinkDoFrame(X86 *c) {
    ret0(c);
}
void BinkNextFrame(X86 *c) {
    ret0(c);
}
void BinkGetRects(X86 *c) {
    ret0(c);
}
void BinkPause(X86 *c) {
    ret0(c);
}
void BinkWait(X86 *c) {
    ret0(c);
}
void BinkService(X86 *c) {
    ret0(c);
}
void BinkCopyToBuffer(X86 *c) {
    ret0(c);
}
void BinkGoto(X86 *c) {
    ret0(c);
}
// Without a decoder a Smacker film is refused, and the guest skips it.
void SmackOpen(X86 *c) {
    ret0(c);
}
void SmackToBuffer(X86 *c) {
    ret0(c);
}
void SmackDoFrame(X86 *c) {
    ret0(c);
}
void SmackToBufferRect(X86 *c) {
    ret0(c);
}
void SmackNextFrame(X86 *c) {
    ret0(c);
}
void SmackGoto(X86 *c) {
    ret0(c);
}
void SmackWait(X86 *c) {
    ret0(c);
}
void SmackSoundOnOff(X86 *c) {
    ret0(c);
}
void SmackClose(X86 *c) {
    ret0(c);
}
#endif

Record *record_for(uint32_t rec) {
#ifdef RECOMP_HAVE_FFMPEG
    return player_for(rec);
#else
    const auto it = fallback_records.find(rec);
    return it == fallback_records.end() ? nullptr : &it->second;
#endif
}
void BinkGetFrameBuffersInfo(X86 *c) {
    const auto *p = record_for(arg(c, 0));
    const uint32_t out = arg(c, 1);
    if (!p)
        return;
    if (!guest_span(out, FRAMEBUFFERS_BYTES)) {
        video_error("frame-buffer info is outside guest memory");
        return;
    }
    std::memset(gm_ptr(out), 0, FRAMEBUFFERS_BYTES);
    const uint32_t width = (p->width + 15) & ~15u, height = (p->height + 15) & ~15u;
    wr32(out, 2);
    wr32(out + 4, width);
    wr32(out + 8, height);
    wr32(out + 12, width / 2);
    wr32(out + 16, height / 2);
    wr32(out + 20, p->last ? (p->last - 1) % 2 : 0);
    for (uint32_t set = 0; set < 2; ++set)
        for (uint32_t plane = 0; plane < 4; ++plane) {
            const uint32_t at = out + 24 + set * 48 + plane * 12;
            wr32(at, plane != 3 || (p->flags & 0x100000) ? 1 : 0);
            wr32(at + 8, plane == 1 || plane == 2 ? width / 2 : width);
        }
}
void BinkRegisterFrameBuffers(X86 *c) {
    auto *p = record_for(arg(c, 0));
    const uint32_t desc = arg(c, 1);
    if (!p)
        return;
    if (!guest_span(desc, FRAMEBUFFERS_BYTES)) {
        video_error("frame-buffer descriptor is outside guest memory");
        return;
    }
    const uint32_t sets = rd32(desc), width = (p->width + 15) & ~15u,
                   height = (p->height + 15) & ~15u;
    if (!sets || sets > 2 || rd32(desc + 4) != width || rd32(desc + 8) != height ||
        rd32(desc + 12) != width / 2 || rd32(desc + 16) != height / 2) {
        video_error("invalid registered frame-buffer dimensions");
        return;
    }
    std::array<Plane, 8> planes{};
    for (uint32_t set = 0; set < sets; ++set)
        for (uint32_t i = 0; i < 4; ++i) {
            const uint32_t at = desc + 24 + set * 48 + i * 12;
            auto &plane = planes[set * 4 + i];
            plane.address = rd32(at + 4);
            plane.pitch = rd32(at + 8);
            plane.width = i == 1 || i == 2 ? width / 2 : width;
            plane.height = i == 1 || i == 2 ? height / 2 : height;
            if (!plane.address && !rd32(at))
                continue;
            if (plane.pitch < plane.width ||
                !guest_span(plane.address,
                            uint64_t(plane.height - 1) * plane.pitch + plane.width)) {
                video_error("invalid registered video plane");
                return;
            }
        }
    p->registered = desc;
    p->sets = sets;
    p->planes = planes;
    wr32(desc + 20, 0);
    if (p->sdk)
        wr32(arg(c, 0) + 0xb8, desc);
}
void BinkGetSummary(X86 *c) {
    const auto *p = record_for(arg(c, 0));
    const uint32_t out = arg(c, 1);
    if (!p)
        return;
    if (!guest_span(out, SUMMARY_BYTES)) {
        video_error("summary is outside guest memory");
        return;
    }
    std::memset(gm_ptr(out), 0, SUMMARY_BYTES);
    wr32(out, p->width);
    wr32(out + 4, p->height);
    wr32(out + 8, host_millis() - p->t0);
    wr32(out + 12, p->fps_num);
    wr32(out + 16, p->fps_den);
    wr32(out + 20, p->fps_num);
    wr32(out + 24, p->fps_den);
    wr32(out + 32, p->count);
    wr32(out + 36, p->decoded);
    wr32(out + 40, p->skipped);
    if (p->count) {
        wr32(out + 100, p->file_bytes / p->count);
        wr32(out + 96,
             uint32_t(std::min<uint64_t>(
                 uint64_t(p->file_bytes) * p->fps_num / p->fps_den / p->count, UINT32_MAX)));
    }
}
void BinkGetRealtime(X86 *c) {
    const auto *p = record_for(arg(c, 0));
    const uint32_t out = arg(c, 1);
    if (!p)
        return;
    if (!guest_span(out, REALTIME_BYTES)) {
        video_error("realtime record is outside guest memory");
        return;
    }
    std::memset(gm_ptr(out), 0, REALTIME_BYTES);
    wr32(out, p->current);
    wr32(out + 4, p->fps_num);
    wr32(out + 8, p->fps_den);
    const uint32_t frames = arg(c, 2) ? std::min(arg(c, 2), p->decoded) : p->decoded;
    wr32(out + 12, frames);
    wr32(out + 16, uint32_t(std::min<uint64_t>(uint64_t(frames) * 1000 * p->fps_den / p->fps_num,
                                               UINT32_MAX)));
}
void BinkShouldSkip(X86 *c) {
    const auto *p = record_for(arg(c, 0));
    if (!p || !p->count || p->paused) {
        set_eax(c, 0);
        return;
    }
    const uint64_t next = uint64_t(p->current) * 1000 * p->fps_den / p->fps_num;
    set_eax(c, uint64_t(host_millis() - p->t0) > next);
}

void BinkDDSurfaceType(X86 *c) {
    ComObj *s = com_this_arg(c);
    uint32_t type = 0;
    if (s && s->kind == K_SURFACE) {
        if (s->bpp == 32 && s->rmask == 0xff0000)
            type = VIDEO_XRGB8888;
        else if (s->bpp == 16 && s->rmask == 0xf800)
            type = VIDEO_RGB565;
        else if (s->bpp == 16 && s->rmask == 0x7c00)
            type = VIDEO_RGB555;
    }
    set_eax(c, type);
}

void BinkGetError(X86 *c) {
    if (!g_error_string)
        g_error_string = heap_alloc(sizeof g_error, true, 16);
    if (g_error_string)
        memcpy(g_mem + g_error_string, g_error, sizeof g_error);
    set_eax(c, g_error_string);
}

#define BINK(name, bytes, fn) {"binkw32.dll", "_Bink" #name "@" #bytes, (bytes) / 4, fn}
#define SMACK(name, bytes, fn) {"smackw32.dll", "_Smack" #name "@" #bytes, (bytes) / 4, fn}

const ImportShim g_video_shims[] = {
    BINK(OpenDirectSound, 4, ret1),
    BINK(GetRects, 8, BinkGetRects),
    BINK(Pause, 8, BinkPause),
    BINK(Open, 8, BinkOpen),
    BINK(OpenMiles, 4, ret0),
    BINK(SetSoundSystem, 8, ret1),
    BINK(DDSurfaceType, 4, BinkDDSurfaceType),
    BINK(DoFrame, 4, BinkDoFrame),
    BINK(NextFrame, 4, BinkNextFrame),
    BINK(Wait, 4, BinkWait),
    BINK(CopyToBuffer, 28, BinkCopyToBuffer),
    BINK(Service, 4, BinkService),
    BINK(GetError, 0, BinkGetError),
    BINK(Close, 4, BinkClose),
    BINK(GetFrameBuffersInfo, 8, BinkGetFrameBuffersInfo),
    BINK(RegisterFrameBuffers, 8, BinkRegisterFrameBuffers),
    BINK(GetSummary, 8, BinkGetSummary),
    BINK(GetRealtime, 12, BinkGetRealtime),
    BINK(ShouldSkip, 4, BinkShouldSkip),
    BINK(Goto, 12, BinkGoto),
    BINK(BufferClose, 4, ret0),
    SMACK(Open, 12, SmackOpen),
    SMACK(SoundUseDirectSound, 4, ret1),
    SMACK(SoundUseMSS, 4, ret1),
    SMACK(DoFrame, 4, SmackDoFrame),
    SMACK(NextFrame, 4, SmackNextFrame),
    SMACK(Wait, 4, SmackWait),
    SMACK(ToBuffer, 28, SmackToBuffer),
    SMACK(ToBufferRect, 8, SmackToBufferRect),
    SMACK(Goto, 8, SmackGoto),
    SMACK(SoundOnOff, 8, SmackSoundOnOff),
    SMACK(Close, 4, SmackClose),
};

} // namespace

void bink_shutdown() {
#ifdef RECOMP_HAVE_FFMPEG
    // Unlike reset, shutdown runs before the guest heap is discarded. Destroy
    // players here so their audio stops before the host's static state dies.
    while (!g_players.empty()) {
        auto it = g_players.begin();
        uint32_t rec = it->first;
        g_players.erase(it);
        heap_free(rec);
    }
    while (!g_smackers.empty()) {
        auto it = g_smackers.begin();
        uint32_t smk = it->first;
        g_smackers.erase(it);
        heap_free(smk);
    }
#endif
#ifndef RECOMP_HAVE_FFMPEG
    for (const auto &[rec, state] : fallback_records)
        heap_free(rec);
    fallback_records.clear();
#endif
}

void bink_reset() {
#ifdef RECOMP_HAVE_FFMPEG
    g_players.clear();
    g_smackers.clear();
#endif
    // mem_init already discarded the old guest heap.
    g_error_string = 0;
    g_error[0] = 0;
    record_override = -1;
#ifndef RECOMP_HAVE_FFMPEG
    fallback_records.clear();
#endif
}
void bink_record_sdk_for_test(int mode) {
    record_override = mode;
}

void bink_register() {
    static bool done = false;
    if (done)
        return;
    done = true;
    imports_register(g_video_shims, std::size(g_video_shims));
}
