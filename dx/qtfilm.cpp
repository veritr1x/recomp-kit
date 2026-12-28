// QuickTime films decoded on the host: the pictures and soundtrack behind the
// runtime's QuickTime (runtime/quicktime.cpp), which keeps the film's clock
// and draws. FFmpeg reads the .mov (Cinepak, Sorenson Video 1 and 3, PCM);
// a build without it opens nothing, and every film is over at once.
#include "dx.h"
#include "host_api.h"
#include "mf_media.h"

#include "../runtime/imports.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace {

struct Film {
    std::string path;
    mf::Media video;
    mf::VideoFrame shown, next; // the picture on screen and the one after it
    bool have_shown = false, have_next = false, ended = false;
    uint32_t serial = 0;
    // The whole soundtrack, decoded at open: interleaved 16-bit samples.
    std::vector<int16_t> pcm;
    int32_t rate = 0, channels = 0;
    int32_t channel = -1; // the host voice, while one is allocated
};

// The video decoder from the top, for a film asked to go back.
bool rewind(Film &f) {
    f.video.close();
    f.have_shown = f.have_next = f.ended = false;
    return f.video.open(f.path);
}

void *open(const char *host_path) {
    auto f = std::make_unique<Film>();
    f->path = host_path;
    if (!f->video.open(f->path))
        return nullptr;
    // The soundtrack, from a second reader so the pictures keep their place.
    mf::Media sound;
    if (f->video.has_audio() && sound.open(f->path) && sound.audio_rate() > 0 &&
        (sound.audio_channels() == 1 || sound.audio_channels() == 2)) {
        sound.fill_audio(SIZE_MAX);
        f->pcm = sound.take_audio();
        f->rate = sound.audio_rate();
        f->channels = sound.audio_channels();
    }
    if (!f->video.has_video() && f->pcm.empty())
        return nullptr;
    return f.release();
}

void stop_sound(void *film) {
    auto *f = static_cast<Film *>(film);
    if (f && f->channel >= 0) {
        host_audio_stop(f->channel);
        dx_free_audio_channel(f->channel);
        f->channel = -1;
    }
}

void close(void *film) {
    stop_sound(film);
    delete static_cast<Film *>(film);
}

bool frame(void *film, double seconds, const uint32_t **argb, int32_t *width, int32_t *height,
           uint32_t *serial) {
    auto *f = static_cast<Film *>(film);
    if (!f || !f->video.has_video())
        return false;
    // Going back means decoding from the start again.
    if (f->have_shown && seconds + 1e-6 < f->shown.pts && !rewind(*f))
        return false;
    for (;;) {
        if (!f->have_next && !f->ended) {
            f->have_next = f->video.next_video(&f->next);
            f->ended = !f->have_next;
            f->video.take_audio(); // the soundtrack has its own reader
        }
        // The next picture takes over once its time has come; the first one
        // shows from the start whatever its stamp.
        if (f->have_next && (!f->have_shown || f->next.pts <= seconds + 1e-6)) {
            std::swap(f->shown, f->next);
            f->have_shown = true;
            f->have_next = false;
            ++f->serial;
            continue;
        }
        break;
    }
    if (!f->have_shown)
        return false;
    *argb = f->shown.argb.data();
    *width = f->shown.width;
    *height = f->shown.height;
    *serial = f->serial;
    return true;
}

void play_sound(void *film, double seconds, int volume) {
    auto *f = static_cast<Film *>(film);
    if (!f || f->pcm.empty())
        return;
    stop_sound(film);
    const size_t frame_bytes = size_t(f->channels) * 2;
    const size_t at = size_t(std::max(0.0, seconds) * f->rate) * frame_bytes;
    const size_t bytes = f->pcm.size() * 2;
    if (at >= bytes)
        return;
    f->channel = dx_alloc_audio_channel();
    if (f->channel < 0)
        return;
    const double v = std::clamp(volume / 256.0, 0.0, 1.0);
    HostAudioPlay p{};
    p.channel = f->channel;
    p.pcm = f->pcm.data();
    p.bytes = uint32_t(bytes);
    p.sample_rate = f->rate;
    p.channels = f->channels;
    p.bits = 16;
    p.volume = v <= 0 ? -10000 : int32_t(std::lround(2000 * std::log10(v)));
    p.start_offset = uint32_t(at);
    host_audio_play(&p);
}

const QuickTimeFilmCodec g_codec = {open, close, frame, play_sound, stop_sound};

} // namespace

const QuickTimeFilmCodec *qtfilm_codec() {
    return &g_codec;
}

void qtfilm_register() {
#ifdef RECOMP_HAVE_FFMPEG
    quicktime_set_film_codec(&g_codec);
#endif
}
