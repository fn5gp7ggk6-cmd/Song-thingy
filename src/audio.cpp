#include "audio.hpp"
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdlib>
#include <thread>
#define DR_MP3_IMPLEMENTATION
#include <dr_mp3.h>
#define DR_WAV_IMPLEMENTATION
#include <dr_wav.h>
#include <stb_vorbis.c>
#undef L
#undef C
#undef R

static void fft(std::vector<std::complex<float>>& a) {
    size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        auto step = std::polar(1.f, -6.2831853f / len);
        for (size_t i = 0; i < n; i += len) {
            std::complex<float> w(1.f, 0.f);
            for (size_t k = 0; k < len / 2; k++, w *= step) {
                auto u = a[i + k], v = a[i + k + len / 2] * w;
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
            }
        }
    }
}

static void process(std::vector<uint8_t> const& file, Spectrogram& out) {
    int16_t* pcm = nullptr;
    int channels = 0, rate = 0;
    size_t frames = 0;
    bool ogg = file.size() > 4 && file[0] == 'O' && file[1] == 'g' && file[2] == 'g';
    bool wav = file.size() > 12 && file[0] == 'R' && file[1] == 'I' && file[2] == 'F' && file[3] == 'F';
    if (wav) {
        unsigned int ch = 0, sr = 0;
        drwav_uint64 n = 0;
        pcm = drwav_open_memory_and_read_pcm_frames_s16(file.data(), file.size(), &ch, &sr, &n, nullptr);
        channels = ch;
        rate = sr;
        frames = n;
    } else if (ogg) {
        int n = stb_vorbis_decode_memory(file.data(), (int)file.size(), &channels, &rate, &pcm);
        if (n > 0) frames = n;
    } else {
        drmp3_config cfg{};
        drmp3_uint64 n = 0;
        pcm = drmp3_open_memory_and_read_pcm_frames_s16(file.data(), file.size(), &cfg, &n, nullptr);
        channels = cfg.channels;
        rate = cfg.sampleRate;
        frames = n;
    }
    if (!pcm || !frames || rate <= 0 || channels <= 0) {
        std::free(pcm);
        return;
    }

    constexpr int N = 2048;
    size_t cols = frames * COLS_PER_SEC / rate + 1;
    out.data.assign(cols * BANDS, 0);
    std::vector<std::complex<float>> buf(N);

    // Band edges in FFT bins, on the mel scale from 0 to 16 kHz (like Audacity)
    float edges[BANDS + 1];
    float top = 2595.f * std::log10(1.f + 16000.f / 700.f);
    for (int b = 0; b <= BANDS; b++) {
        float hz = 700.f * (std::pow(10.f, top * b / BANDS / 2595.f) - 1.f);
        edges[b] = std::min(hz * N / rate, N / 2 - 2.f);
    }

    std::vector<float> mag(N / 2);
    for (size_t c = 0; c < cols; c++) {
        long long start = (long long)(c * rate / COLS_PER_SEC) - N / 2;
        for (int i = 0; i < N; i++) {
            long long f = start + i;
            float v = 0.f;
            if (f >= 0 && f < (long long)frames) {
                for (int ch = 0; ch < channels; ch++) v += pcm[f * channels + ch];
                v /= 32768.f * channels;
            }
            buf[i] = v * (0.5f - 0.5f * std::cos(6.2831853f * i / (N - 1)));
        }
        fft(buf);
        for (int k = 0; k < N / 2; k++) mag[k] = std::abs(buf[k]);
        for (int b = 0; b < BANDS; b++) {
            float lo = edges[b], hi = edges[b + 1], peak = 0.f;
            if (hi - lo < 1.f) { // narrower than one bin: interpolate
                float mid = (lo + hi) / 2.f;
                int k = (int)mid;
                peak = mag[k] + (mag[k + 1] - mag[k]) * (mid - k);
            }
            else for (int k = (int)lo; k < (int)hi; k++) peak = std::max(peak, mag[k]);
            float db = 20.f * std::log10(peak / (N / 4.f) + 1e-9f);
            // Audacity's defaults: 20 dB gain, 80 dB range
            out.data[c * BANDS + b] = (uint8_t)std::clamp((db + 100.f) / 80.f * 255.f, 0.f, 255.f);
        }
    }
    std::free(pcm);
}

std::shared_ptr<Spectrogram> analyze(std::vector<uint8_t> file) {
    auto result = std::make_shared<Spectrogram>();
    std::thread([result, file = std::move(file)] {
        process(file, *result);
        result->ready = true;
    }).detach();
    return result;
}
