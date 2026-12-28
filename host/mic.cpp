#include "mic.hpp"

#include "../runtime/src/iop/usb.hpp"

#include <SDL.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace ps2host {

namespace {

struct Mic {
    SDL_AudioDeviceID id = 0;
    int channels = 0;
    std::string name;
};
Mic g_mic[2];
bool g_swap = false;
float g_gain = 1.0f;
int g_peak[2] = {0, 0};
unsigned long long g_frames = 0;
unsigned long long g_empty = 0, g_short = 0, g_clears = 0;  // milliseconds with no sound waiting, with too little, and times the old sound was dropped

constexpr int kRate = 48000;
constexpr int kMaxKeep = kRate / 10;  // more than 100 ms waiting: the microphone runs ahead of the game, drop the old part

bool open_mic(Mic &m, const char *want, const char *label) {
    if (!want || !*want) return false;
    const int n = SDL_GetNumAudioDevices(1);
    const char *pick = nullptr;
    std::string w = want;
    if (w != "default") {
        for (int i = 0; i < n && !pick; ++i) {
            const char *name = SDL_GetAudioDeviceName(i, 1);
            if (name && std::string(name).find(w) != std::string::npos) pick = name;
        }
        if (!pick) {
            std::fprintf(stderr, "[mic] %s: no capture device with \"%s\" in its name (PS2_MIC_LIST=1 shows them)\n", label, want);
            return false;
        }
    }
    SDL_AudioSpec spec{}, have{};
    spec.freq = kRate;
    spec.format = AUDIO_S16SYS;
    spec.channels = 2;
    spec.samples = 512;
    m.id = SDL_OpenAudioDevice(pick, 1, &spec, &have, SDL_AUDIO_ALLOW_CHANNELS_CHANGE);
    if (!m.id) {
        std::fprintf(stderr, "[mic] %s: cannot open %s: %s\n", label, pick ? pick : "the default capture device", SDL_GetError());
        return false;
    }
    m.channels = have.channels;
    m.name = pick ? pick : "default";
    SDL_PauseAudioDevice(m.id, 0);
    std::fprintf(stderr, "[mic] %s: %s, %d channel%s, %d Hz\n", label, m.name.c_str(), have.channels, have.channels == 1 ? "" : "s", have.freq);
    return true;
}

// Takes up to `frames` frames from this device, once. Channel 0 goes to `out0` and, if given, channel 1 (or channel 0 again
// for a mono device) to `out1`; both outputs have a stride of 2 samples. Returns how many frames it gave.
int take(const Mic &m, std::int16_t *out0, std::int16_t *out1, int frames) {
    if (!m.id) return 0;
    const int bytes_per_frame = 2 * m.channels;
    int avail = static_cast<int>(SDL_GetQueuedAudioSize(m.id)) / bytes_per_frame;
    if (avail > kMaxKeep) {
        ++g_clears;
        SDL_ClearQueuedAudio(m.id);  // ps2run is behind real time or the device runs fast: the sound that is too old goes
        return 0;
    }
    const int n = std::min(avail, frames);
    if (n <= 0) { ++g_empty; return 0; }
    if (n < frames) ++g_short;
    static thread_local std::vector<std::int16_t> tmp;
    tmp.resize(static_cast<std::size_t>(n) * m.channels);
    SDL_DequeueAudio(m.id, tmp.data(), static_cast<Uint32>(n * bytes_per_frame));
    auto put = [&](std::int16_t *dst, int c) {
        for (int i = 0; i < n; ++i) {
            float v = tmp[static_cast<std::size_t>(i) * m.channels + c] * g_gain;
            v = std::max(-32768.0f, std::min(32767.0f, v));
            dst[i * 2] = static_cast<std::int16_t>(v);
        }
    };
    put(out0, 0);
    if (out1) put(out1, std::min(1, m.channels - 1));
    return n;
}

int capture(std::int16_t *dst, int frames) {
    std::memset(dst, 0, sizeof(std::int16_t) * 2 * static_cast<std::size_t>(frames));
    const int l = g_swap ? 1 : 0, r = g_swap ? 0 : 1;  // dst offsets of player 1 and player 2
    if (g_mic[0].id) {
        // a stereo device gives both players from the same frames (its second channel is player 2, unless a microphone of
        // its own is set for player 2); the queue must be read once, or the two players would eat the sound twice as fast
        take(g_mic[0], dst + l, (g_mic[0].channels >= 2 && !g_mic[1].id) ? dst + r : nullptr, frames);
    }
    if (g_mic[1].id) take(g_mic[1], dst + r, nullptr, frames);
    for (int i = 0; i < frames; ++i) {
        g_peak[0] = std::max(g_peak[0], std::abs(static_cast<int>(dst[2 * i + l])));
        g_peak[1] = std::max(g_peak[1], std::abs(static_cast<int>(dst[2 * i + r])));
    }
    g_frames += frames;
    return frames;  // what a device did not have is silence; the call always fills the whole millisecond
}

}

void mic_start() {
    if (const char *l = std::getenv("PS2_MIC_LIST"); l && *l == '1') {
        const int n = SDL_GetNumAudioDevices(1);
        std::fprintf(stderr, "[mic] %d capture device%s (SDL driver %s):\n", n, n == 1 ? "" : "s", SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?");
        for (int i = 0; i < n; ++i) std::fprintf(stderr, "[mic]   %d: %s\n", i, SDL_GetAudioDeviceName(i, 1));
    }
    const char *m1 = std::getenv("PS2_MIC1"), *m2 = std::getenv("PS2_MIC2");
    if (!(m1 && *m1) && !(m2 && *m2)) return;
    if (const char *s = std::getenv("PS2_MIC_SWAP"); s && *s == '1') g_swap = true;
    if (const char *g = std::getenv("PS2_MIC_GAIN"); g && std::atof(g) > 0) g_gain = static_cast<float>(std::atof(g));
    const bool a = open_mic(g_mic[0], m1, "player 1");
    const bool b = open_mic(g_mic[1], m2, "player 2");
    if (a || b) ps2::iop::usb::set_capture(capture);
}

void mic_stop() {
    if (g_frames) std::fprintf(stderr, "[mic] sent %.1f s to the game; loudest sample: player 1 %d, player 2 %d (of 32767); %llu ms without sound waiting, %llu ms with too little, old sound dropped %llu times\n", g_frames / 48000.0, g_peak[0], g_peak[1], g_empty, g_short, g_clears);
    g_frames = 0;
    ps2::iop::usb::set_capture(nullptr);
    for (Mic &m : g_mic) {
        if (m.id) SDL_CloseAudioDevice(m.id);
        m = Mic{};
    }
}

}
