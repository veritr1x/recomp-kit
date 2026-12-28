// MCI devices. Digital video (the "avivideo" device): the guest opens a movie file,
// places it in its window and plays it with MCI_NOTIFY, then waits for
// MM_MCINOTIFY. Decoding is mf::Media (FFmpeg); frames go to the window
// through host_display_present_window, paced by the wall clock, and the
// soundtrack is streamed to one host audio channel. One device at a time,
// which is what the games that use MCI for their intros open.
//
// CD audio (the "cdaudio" device): the disc is the game's configured track
// files ([media] cd_tracks), played by redbook.cpp. A game opens it, sets
// TMSF time, asks whether it can play, then plays one track at a time
// (MCI_FROM track, MCI_TO the next) with MCI_NOTIFY, pausing and resuming.
#include "com.h"
#include "dx.h"
#include "host_api.h"
#include "mf_media.h"
#include "../runtime/display_seam.h"
#include "../runtime/imports.h"
#include "../runtime/win32.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace {
constexpr uint32_t MCI_OPEN = 0x803, MCI_CLOSE = 0x804, MCI_PLAY = 0x806, MCI_SEEK = 0x807,
                   MCI_STOP = 0x808, MCI_PAUSE = 0x809, MCI_STATUS = 0x814, MCI_RESUME = 0x855,
                   MCI_WINDOW = 0x841, MCI_PUT = 0x842, MCI_WHERE = 0x843, MCI_GETDEVCAPS = 0x80b,
                   MCI_SET = 0x80d;
constexpr uint32_t MCI_NOTIFY = 0x1, MCI_OPEN_TYPE = 0x2000, MCI_OPEN_ELEMENT = 0x200,
                   MCI_STATUS_ITEM = 0x100, MCI_DGV_RECT = 0x10000;
constexpr uint32_t MCI_STATUS_LENGTH = 1, MCI_STATUS_POSITION = 2, MCI_STATUS_NUMBER_OF_TRACKS = 3,
                   MCI_STATUS_MODE = 4, MCI_STATUS_MEDIA_PRESENT = 5, MCI_STATUS_TIME_FORMAT = 6,
                   MCI_STATUS_READY = 7, MCI_STATUS_CURRENT_TRACK = 8;
constexpr uint32_t MCI_FROM = 0x4, MCI_TO = 0x8, MCI_TRACK = 0x10, MCI_OPEN_TYPE_ID = 0x1000,
                   MCI_SET_TIME_FORMAT = 0x400, MCI_GETDEVCAPS_ITEM = 0x100;
constexpr uint32_t MCI_FORMAT_MILLISECONDS = 0, MCI_FORMAT_MSF = 2, MCI_FORMAT_TMSF = 10;
constexpr uint32_t MCI_DEVTYPE_CD_AUDIO = 516, MCI_GETDEVCAPS_DEVICE_TYPE = 4;
constexpr uint32_t MCI_MODE_STOP = 525, MCI_MODE_PLAY = 526, MCI_MODE_PAUSE = 529;
constexpr uint32_t MCIERR_INVALID_DEVICE_ID = 257, MCIERR_FILE_NOT_FOUND = 275,
                   MCIERR_UNSUPPORTED_FUNCTION = 274, MCIERR_DEVICE_NOT_READY = 276,
                   MCIERR_OUTOFRANGE = 282;
constexpr uint32_t MM_MCINOTIFY = 0x3b9, MCI_NOTIFY_SUCCESSFUL = 1, MCI_NOTIFY_SUPERSEDED = 2,
                   MCI_NOTIFY_ABORTED = 4;
constexpr uint32_t kDevice = 1, kCdDevice = 2;

double now_seconds() {
    using clock = std::chrono::steady_clock;
    static const clock::time_point t0 = clock::now();
    return std::chrono::duration<double>(clock::now() - t0).count();
}

struct Movie {
    bool open = false, playing = false, done = false, paused = false;
    std::string path;
    std::unique_ptr<mf::Media> media;
    uint32_t notify_hwnd = 0;
    bool notify = false;
    int32_t rect[4] = {0, 0, 0, 0}; // x, y, width, height in the guest's display
    double position = 0, clock0 = 0;
    mf::VideoFrame cur, next;
    bool have_next = false, have_cur = false;
    int32_t channel = -1;
    bool audio_started = false;
    std::vector<uint32_t> screen;
};
Movie g;

void audio_stop() {
    if (g.channel >= 0) {
        host_audio_stop(g.channel);
        dx_free_audio_channel(g.channel);
        g.channel = -1;
    }
    g.audio_started = false;
}

bool load(const std::string &host) {
    g.media = std::make_unique<mf::Media>();
    if (!g.media->open(host) || !g.media->has_video()) {
        g.media.reset();
        return false;
    }
    g.have_next = g.have_cur = g.done = false;
    g.position = 0;
    return true;
}

void post_mci_notify(uint32_t hwnd, uint32_t status, uint32_t device) {
    // MCI_PLAY's callback is a 16-bit window handle in the low word; the
    // guest's main window is the one it means when the full handle differs.
    const uint32_t main = host_main_window();
    if (main && (hwnd & 0xffffu) == (main & 0xffffu))
        hwnd = main;
    host_post_message(hwnd, MM_MCINOTIFY, status, device);
}

void post_notify(uint32_t status) {
    if (!g.notify)
        return;
    g.notify = false;
    post_mci_notify(g.notify_hwnd, status, kDevice);
}

// The cdaudio device: disc positions are milliseconds here, converted to and
// from the guest's time format (TMSF, MSF or milliseconds).
struct Cd {
    bool open = false, playing = false, notify = false;
    uint32_t notify_hwnd = 0, format = MCI_FORMAT_MSF;
    uint32_t position = 0, end = 0; // where a resume starts, and where play stops
};
Cd cd;

void cd_notify(uint32_t status) {
    if (!cd.notify)
        return;
    cd.notify = false;
    post_mci_notify(cd.notify_hwnd, status, kCdDevice);
}

uint32_t msf_ms(uint32_t v) {
    return ((v & 0xff) * 60 + ((v >> 8) & 0xff)) * 1000 + ((v >> 16) & 0xff) * 1000 / 75;
}
uint32_t ms_msf(uint32_t ms) {
    const uint32_t s = ms / 1000, f = (ms % 1000) * 75 / 1000;
    return (s / 60) | ((s % 60) << 8) | (f << 16);
}
// A guest position to disc milliseconds; false when it names no track.
bool cd_to_ms(uint32_t v, uint32_t *ms) {
    if (cd.format == MCI_FORMAT_MILLISECONDS) {
        *ms = v;
        return true;
    }
    if (cd.format == MCI_FORMAT_MSF) {
        *ms = msf_ms(v);
        return true;
    }
    uint32_t start, end;
    const uint32_t track = v & 0xff;
    if (track == redbook_track_count() + 1 && redbook_track_span(track - 1, &start, &end)) {
        *ms = end; // MCI_TO the track after the last: the end of the disc
        return true;
    }
    if (!redbook_track_span(track, &start, &end))
        return false;
    *ms = start + msf_ms(v >> 8);
    return true;
}
uint32_t cd_from_ms(uint32_t ms) {
    if (cd.format == MCI_FORMAT_MILLISECONDS)
        return ms;
    if (cd.format == MCI_FORMAT_MSF)
        return ms_msf(ms);
    for (uint32_t n = 1, start, end; redbook_track_span(n, &start, &end); ++n)
        if (ms < end || n == redbook_track_count())
            return n | (ms_msf(ms - std::min(ms, start)) << 8);
    return 0;
}
uint32_t cd_track_at(uint32_t ms) {
    for (uint32_t n = 1, start, end; redbook_track_span(n, &start, &end); ++n)
        if (ms < end)
            return n;
    return redbook_track_count();
}

void cd_pump() {
    if (cd.playing && !redbook_playing()) {
        cd.playing = false;
        cd.position = cd.end;
        cd_notify(MCI_NOTIFY_SUCCESSFUL);
    }
}

// Plays from `from` to `to` (guest positions in the current time format); a
// bare play resumes the paused range. Shared by the command and string forms.
uint32_t cd_play(bool has_from, uint32_t from_v, bool has_to, uint32_t to_v, bool notify,
                 uint32_t hwnd) {
    uint32_t from = cd.position, to = 0, start, end;
    redbook_track_span(redbook_track_count(), &start, &end);
    to = end;
    if (has_from && !cd_to_ms(from_v, &from))
        return MCIERR_OUTOFRANGE;
    if (has_to && !cd_to_ms(to_v, &to))
        return MCIERR_OUTOFRANGE;
    if (!has_from && !has_to && cd.end > from)
        to = cd.end; // a bare play resumes the paused range
    if (cd.playing)
        cd_notify(MCI_NOTIFY_SUPERSEDED);
    // The track files are one per track: play to the end of the one the
    // range starts in, which is all a game playing a track at a time asks.
    if (!redbook_play(from, to)) {
        cd.playing = false;
        return MCIERR_OUTOFRANGE;
    }
    cd.playing = true;
    cd.position = from;
    cd.end = to;
    if (notify) {
        cd.notify = true;
        cd.notify_hwnd = hwnd;
    }
    return 0;
}

uint32_t cd_command(uint32_t msg, uint32_t flags, uint32_t p) {
    switch (msg) {
    case MCI_CLOSE:
        if (cd.playing)
            cd_notify(MCI_NOTIFY_ABORTED);
        redbook_stop();
        redbook_close();
        cd = Cd{};
        return 0;
    case MCI_SET:
        if ((flags & MCI_SET_TIME_FORMAT) && p && gm_valid(p, 8))
            cd.format = rd32(p + 4);
        return 0;
    case MCI_GETDEVCAPS:
        if ((flags & MCI_GETDEVCAPS_ITEM) && p && gm_valid(p, 12)) {
            const uint32_t item = rd32(p + 8);
            // Every capability a CD player has is TRUE (can play, eject, has
            // audio); it records, saves and shows video no more than a disc.
            uint32_t v = item == MCI_GETDEVCAPS_DEVICE_TYPE ? MCI_DEVTYPE_CD_AUDIO
                         : (item == 1 || item == 3 || item == 6 || item == 9 || item == 11) ? 0
                                                                                            : 1;
            wr32(p + 4, v);
        }
        return 0;
    case MCI_PLAY: {
        const bool valid = p && gm_valid(p, 12);
        return cd_play(valid && (flags & MCI_FROM), valid ? rd32(p + 4) : 0,
                       valid && (flags & MCI_TO), valid ? rd32(p + 8) : 0,
                       (flags & MCI_NOTIFY) && p && gm_valid(p, 4), p ? rd32(p) : 0);
    }
    case MCI_SEEK:
        if (cd.playing)
            cd_notify(MCI_NOTIFY_ABORTED);
        redbook_stop();
        cd.playing = false;
        if (p && gm_valid(p, 8) && (flags & MCI_TO))
            cd_to_ms(rd32(p + 4), &cd.position);
        cd.end = 0;
        return 0;
    case MCI_PAUSE:
    case MCI_STOP:
        if (cd.playing) {
            cd.position = redbook_position();
            cd_notify(MCI_NOTIFY_ABORTED);
        }
        redbook_stop();
        cd.playing = false;
        if (msg == MCI_STOP)
            cd.end = 0;
        return 0;
    case MCI_RESUME:
        return cd_command(MCI_PLAY, flags & MCI_NOTIFY, p);
    case MCI_STATUS:
        if ((flags & MCI_STATUS_ITEM) && p && gm_valid(p, 16)) {
            const uint32_t item = rd32(p + 8), track = (flags & MCI_TRACK) ? rd32(p + 12) : 0;
            const uint32_t now = cd.playing ? redbook_position() : cd.position;
            uint32_t v = 0, start = 0, end = 0;
            switch (item) {
            case MCI_STATUS_MODE:
                v = cd.playing ? MCI_MODE_PLAY : MCI_MODE_STOP;
                break;
            case MCI_STATUS_NUMBER_OF_TRACKS:
                v = redbook_track_count();
                break;
            case MCI_STATUS_MEDIA_PRESENT:
            case MCI_STATUS_READY:
                v = 1;
                break;
            case MCI_STATUS_TIME_FORMAT:
                v = cd.format;
                break;
            case MCI_STATUS_CURRENT_TRACK:
                v = cd_track_at(now);
                break;
            case MCI_STATUS_LENGTH:
                if (track) {
                    if (!redbook_track_span(track, &start, &end))
                        return MCIERR_OUTOFRANGE;
                    // A track's length is a duration: MSF even in TMSF.
                    v = cd.format == MCI_FORMAT_MILLISECONDS ? end - start : ms_msf(end - start);
                } else {
                    redbook_track_span(redbook_track_count(), &start, &end);
                    v = cd.format == MCI_FORMAT_MILLISECONDS ? end : ms_msf(end);
                }
                break;
            case MCI_STATUS_POSITION:
                if (track) {
                    if (!redbook_track_span(track, &start, &end))
                        return MCIERR_OUTOFRANGE;
                    v = cd_from_ms(start);
                } else {
                    v = cd_from_ms(now);
                }
                break;
            default:
                return MCIERR_UNSUPPORTED_FUNCTION;
            }
            wr32(p + 4, v);
        }
        return 0;
    default:
        return 0;
    }
}

bool is_cdaudio(uint32_t flags, uint32_t p) {
    if (!(flags & MCI_OPEN_TYPE) || !gm_valid(p, 12))
        return false;
    if (flags & MCI_OPEN_TYPE_ID)
        return (rd32(p + 8) & 0xffffu) == MCI_DEVTYPE_CD_AUDIO;
    std::string type = gm_str(rd32(p + 8));
    for (auto &ch : type)
        ch = char(tolower((unsigned char)ch));
    return type == "cdaudio";
}

void present(const mf::VideoFrame &f) {
    uint32_t mw = 0, mh = 0, bpp = 0;
    win32_display_mode(&mw, &mh, &bpp);
    if (!mw || !mh) {
        mw = (uint32_t)f.width;
        mh = (uint32_t)f.height;
    }
    int x = g.rect[0], y = g.rect[1], w = g.rect[2], h = g.rect[3];
    if (w <= 0 || h <= 0) { // no MCI_PUT: the film's own size, centred
        w = f.width;
        h = f.height;
        x = ((int)mw - w) / 2;
        y = ((int)mh - h) / 2;
    }
    g.screen.assign((size_t)mw * mh, 0xff000000u);
    for (int dy = 0; dy < h; ++dy) {
        const int oy = y + dy;
        if (oy < 0 || oy >= (int)mh)
            continue;
        const uint32_t *row = f.argb.data() + (size_t)(dy * f.height / h) * f.width;
        for (int dx = 0; dx < w; ++dx) {
            const int ox = x + dx;
            if (ox >= 0 && ox < (int)mw)
                g.screen[(size_t)oy * mw + ox] = 0xff000000u | row[dx * f.width / w];
        }
    }
    host_display_present_window(g.screen.data(), (int)mw, (int)mh);
}

void feed_audio() {
    if (!g.media->has_audio())
        return;
    const uint32_t ahead = (uint32_t)g.media->audio_rate() * g.media->audio_channels();
    if (g.audio_started && host_audio_queued_bytes(g.channel) >= ahead)
        return;
    std::vector<int16_t> pcm = g.media->take_audio();
    if (pcm.empty())
        return;
    if (!g.audio_started) {
        if (g.channel < 0)
            g.channel = dx_alloc_audio_channel();
        if (g.channel < 0)
            return;
        HostAudioPlay p{};
        p.channel = g.channel;
        p.pcm = pcm.data();
        p.bytes = (uint32_t)pcm.size() * 2;
        p.sample_rate = g.media->audio_rate();
        p.channels = g.media->audio_channels();
        p.bits = 16;
        host_audio_play(&p);
        g.audio_started = host_audio_stream(g.channel) >= 0;
    } else {
        host_audio_queue(g.channel, pcm.data(), (uint32_t)pcm.size() * 2);
    }
}

// Presents the newest frame that is due and holds the first that is not.
void advance() {
    if (!g.playing)
        return;
    if (!g.media) { // undecodable: the film is over before it starts
        g.playing = false;
        g.done = true;
        post_notify(MCI_NOTIFY_SUCCESSFUL);
        return;
    }
    const double t = g.position + (now_seconds() - g.clock0);
    bool show = false;
    if (g.have_next && g.next.pts <= t) {
        g.cur = std::move(g.next);
        g.have_next = false;
        g.have_cur = show = true;
    }
    while (!g.have_next && !g.done) {
        mf::VideoFrame f;
        if (!g.media->next_video(&f)) {
            g.done = true;
            break;
        }
        if (f.pts <= t) {
            g.cur = std::move(f);
            g.have_cur = show = true;
        } else {
            g.next = std::move(f);
            g.have_next = true;
        }
    }
    feed_audio();
    if (show && g.have_cur)
        present(g.cur);
    if (g.done && !g.have_next && (!g.audio_started || !host_audio_queued_bytes(g.channel))) {
        g.playing = false;
        post_notify(MCI_NOTIFY_SUCCESSFUL);
    }
}

void close_movie() {
    if (g.playing)
        post_notify(MCI_NOTIFY_ABORTED);
    audio_stop();
    g = Movie{};
}

uint32_t open_cmd(uint32_t flags, uint32_t p) {
    if (!p || !gm_valid(p, 16))
        return MCIERR_UNSUPPORTED_FUNCTION;
    if (!(flags & MCI_OPEN_ELEMENT)) {
        // MCI_OPEN_TYPE alone loads the driver: nothing to play yet.
        wr32(p + 4, kDevice);
        return 0;
    }
    const std::string name = gm_str(rd32(p + 12));
    const std::string host = win32_host_path_op(name, WIN32_FILE_READ);
    close_movie();
    if (host.empty()) {
        LOGW("mci: cannot play %s (not found)", name.c_str());
        return MCIERR_FILE_NOT_FOUND;
    }
    if (!load(host)) {
        // The film is there but this build cannot decode it (the web build
        // has no FFmpeg). It opens anyway and ends as soon as it is played:
        // a game waiting for MM_MCINOTIFY moves on instead of waiting for ever.
        LOGW("mci: cannot decode %s; it will end at once", name.c_str());
        g.media.reset();
    }
    g.open = true;
    g.path = host;
    wr32(p + 4, kDevice);
    if (g.media)
        LOGV("mci: opened %s, %dx%d", name.c_str(), g.media->width(), g.media->height());
    return 0;
}

void m_mciSendCommandA(X86 *c) {
    const uint32_t id = arg(c, 0), msg = arg(c, 1), flags = arg(c, 2), p = arg(c, 3);
    uint32_t rc = 0;
    if (msg == MCI_OPEN) {
        if (is_cdaudio(flags, p)) {
            // No configured tracks is a drive with no disc in it.
            if (!cd.open && !redbook_open()) {
                set_eax(c, MCIERR_DEVICE_NOT_READY);
                return;
            }
            cd.open = true;
            wr32(p + 4, kCdDevice);
            set_eax(c, 0);
            return;
        }
        set_eax(c, open_cmd(flags, p));
        return;
    }
    if (id == kCdDevice) {
        set_eax(c, cd.open            ? cd_command(msg, flags, p)
                   : msg == MCI_CLOSE ? 0
                                      : MCIERR_INVALID_DEVICE_ID);
        return;
    }
    if (id != kDevice || (!g.open && msg != MCI_CLOSE)) {
        set_eax(c, msg == MCI_CLOSE ? 0 : MCIERR_INVALID_DEVICE_ID);
        return;
    }
    switch (msg) {
    case MCI_CLOSE:
        close_movie();
        break;
    case MCI_PUT:
        if ((flags & MCI_DGV_RECT) && p && gm_valid(p, 20))
            for (int k = 0; k < 4; ++k)
                g.rect[k] = (int32_t)rd32(p + 4 + 4 * k); // x, y, width, height
        break;
    case MCI_PLAY:
    case MCI_RESUME:
        if ((flags & MCI_NOTIFY) && p && gm_valid(p, 4)) {
            g.notify = true;
            g.notify_hwnd = rd32(p);
        }
        if (!g.playing) {
            g.playing = true;
            g.clock0 = now_seconds();
        }
        g.paused = false;
        break;
    case MCI_PAUSE:
    case MCI_STOP:
        if (g.playing) {
            g.position += now_seconds() - g.clock0;
            g.playing = false;
        }
        g.paused = msg == MCI_PAUSE;
        if (g.channel >= 0)
            audio_stop();
        break;
    case MCI_SEEK: // a film is only ever sought to its start; any seek restarts it
        audio_stop();
        g.playing = false;
        if (g.media && !load(g.path))
            rc = MCIERR_FILE_NOT_FOUND;
        break;
    case MCI_STATUS:
        if ((flags & MCI_STATUS_ITEM) && p && gm_valid(p, 12)) {
            const uint32_t item = rd32(p + 8);
            uint32_t v = 0;
            if (item == MCI_STATUS_MODE)
                v = g.playing ? MCI_MODE_PLAY : g.paused ? MCI_MODE_PAUSE : MCI_MODE_STOP;
            else if (item == MCI_STATUS_LENGTH)
                v = (uint32_t)(g.media ? g.media->duration() * 1000 : 0);
            else if (item == MCI_STATUS_POSITION)
                v = (uint32_t)((g.position + (g.playing ? now_seconds() - g.clock0 : 0)) * 1000);
            wr32(p + 4, v);
        }
        break;
    case MCI_WINDOW:
    case MCI_WHERE:
        break; // the film draws in the game's own window
    default:
        rc = MCIERR_UNSUPPORTED_FUNCTION;
    }
    set_eax(c, rc);
}

// mciGetDeviceIDA(name): the open device, whatever it is called.
void m_mciGetDeviceIDA(X86 *c) {
    set_eax(c, g.open ? kDevice : cd.open ? kCdDevice : 0);
}

// mciSendStringA(command, return buffer, its size, callback window): the
// command-string form, for the cdaudio device only ("open cdaudio", "set
// cdaudio time format tmsf", "play cdaudio from 2 to 3 notify", "status
// cdaudio mode", "stop cdaudio", "close cdaudio"; Rock Raiders plays its
// music this way). Any other device is not there, so a game that plays its
// MIDI music through MCI goes on silently.
std::vector<std::string> mci_words(std::string s) {
    for (auto &ch : s)
        ch = char(tolower((unsigned char)ch));
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && isspace((unsigned char)s[i]))
            ++i;
        size_t j = i;
        while (j < s.size() && !isspace((unsigned char)s[j]))
            ++j;
        if (j > i)
            out.push_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

bool mci_number(const std::string &w, uint32_t *v) {
    // TMSF and MSF positions can be written t:m:s:f; each field is a byte.
    uint32_t value = 0, shift = 0, field = 0;
    bool any = false;
    for (char ch : w) {
        if (ch == ':') {
            value |= field << shift;
            shift += 8;
            field = 0;
        } else if (ch >= '0' && ch <= '9') {
            field = field * 10 + uint32_t(ch - '0');
            any = true;
        } else {
            return false;
        }
    }
    *v = value | (field << shift);
    return any;
}

uint32_t cd_string(const std::vector<std::string> &w, std::string *reply, uint32_t hwnd) {
    const std::string &verb = w[0];
    auto has = [&](const char *word) { return std::find(w.begin(), w.end(), word) != w.end(); };
    if (verb == "open") {
        if (!cd.open && !redbook_open())
            return MCIERR_DEVICE_NOT_READY;
        cd.open = true;
        *reply = "1";
        return 0;
    }
    if (!cd.open)
        return verb == "close" ? 0 : MCIERR_INVALID_DEVICE_ID;
    if (verb == "close")
        return cd_command(MCI_CLOSE, 0, 0);
    if (verb == "stop" || verb == "pause")
        return cd_command(verb == "stop" ? MCI_STOP : MCI_PAUSE, 0, 0);
    if (verb == "set") {
        // set cdaudio time format tmsf|msf|milliseconds|ms
        for (size_t i = 2; i + 2 < w.size(); ++i)
            if (w[i] == "time" && w[i + 1] == "format") {
                const std::string &f = w[i + 2];
                cd.format = f == "tmsf"  ? MCI_FORMAT_TMSF
                            : f == "msf" ? MCI_FORMAT_MSF
                                         : MCI_FORMAT_MILLISECONDS;
            }
        return 0;
    }
    if (verb == "play" || verb == "resume") {
        bool has_from = false, has_to = false;
        uint32_t from = 0, to = 0;
        for (size_t i = 2; i + 1 < w.size(); ++i) {
            if (w[i] == "from")
                has_from = mci_number(w[i + 1], &from);
            else if (w[i] == "to")
                has_to = mci_number(w[i + 1], &to);
        }
        return cd_play(has_from, from, has_to, to, has("notify"), hwnd);
    }
    if (verb == "status" && w.size() >= 3) {
        const std::string item = w[2] + (w.size() >= 4 ? " " + w[3] : "");
        const uint32_t now = cd.playing ? redbook_position() : cd.position;
        if (w[2] == "mode")
            *reply = cd.playing ? "playing" : "stopped";
        else if (item == "current track")
            *reply = std::to_string(cd_track_at(now));
        else if (item == "number of")
            *reply = std::to_string(redbook_track_count());
        else if (item == "media present" || w[2] == "ready")
            *reply = "true";
        else if (w[2] == "position")
            *reply = std::to_string(cd_from_ms(now));
        else
            return MCIERR_UNSUPPORTED_FUNCTION;
        return 0;
    }
    return 0;
}

void m_mciSendStringA(X86 *c) {
    const std::vector<std::string> w = mci_words(gm_str(arg(c, 0)));
    const uint32_t buf = arg(c, 1), cap = arg(c, 2), hwnd = arg(c, 3);
    if (buf && cap && gm_valid(buf, 1))
        wr8(buf, 0);
    if (w.size() < 2 || w[1] != "cdaudio") {
        set_eax(c, 275); // MCIERR_FILE_NOT_FOUND: no such device
        return;
    }
    std::string reply;
    const uint32_t rc = cd_string(w, &reply, hwnd);
    LOGV("mci: \"%s\" -> %u \"%s\"", gm_str(arg(c, 0)).c_str(), rc, reply.c_str());
    if (!rc && buf && cap && gm_valid(buf, cap))
        gm_put_str(buf, reply.c_str(), cap);
    set_eax(c, rc);
}

const ImportShim shims[] = {
    {"WINMM.dll", "mciSendCommandA", 4, m_mciSendCommandA},
    {"_INMM.dll", "mciSendCommandA", 4, m_mciSendCommandA},
    // A store build may import WinMM's MCI from a renamed wrapper, WIN32.dll.
    {"WIN32.dll", "mciSendCommandA", 4, m_mciSendCommandA},
    {"WINMM.dll", "mciGetDeviceIDA", 1, m_mciGetDeviceIDA},
    {"WINMM.dll", "mciSendStringA", 4, m_mciSendStringA},
};
} // namespace

void mci_frame_pump(X86 *c) {
    if (c) {
        advance();
        cd_pump();
    }
}
void mci_register() {
    imports_register(shims, std::size(shims));
}
