#include "hyp_asr.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>

bool hyp::asr::read_wav(const std::filesystem::path& path, std::vector<float>& out) {
    std::ifstream in(path, std::ios::binary);
    std::vector<char> b((std::istreambuf_iterator<char>(in)), {});
    if (b.size() < 44 || std::memcmp(b.data(), "RIFF", 4) || std::memcmp(b.data() + 8, "WAVE", 4)) return false;
    uint16_t channels = 1, bits = 16;
    uint32_t rate = 16000;
    size_t pos = 12;
    while (pos + 8 <= b.size()) {
        uint32_t size;
        std::memcpy(&size, b.data() + pos + 4, 4);
        if (!std::memcmp(b.data() + pos, "fmt ", 4)) {
            if (size < 16 || b.size() - pos < 24) return false;
            std::memcpy(&channels, b.data() + pos + 10, 2);
            std::memcpy(&rate, b.data() + pos + 12, 4);
            std::memcpy(&bits, b.data() + pos + 22, 2);
        } else if (!std::memcmp(b.data() + pos, "data", 4)) {
            if (bits != 16 || rate == 0 || channels == 0 || channels > 2) return false;
            size_t frames = std::min<size_t>(size, b.size() - pos - 8) / (2 * channels);
            std::vector<float> mono(frames);
            for (size_t i = 0; i < frames; i++) {
                float sum = 0;
                for (int c = 0; c < channels; c++) {
                    int16_t s;
                    std::memcpy(&s, b.data() + pos + 8 + (i * channels + c) * 2, 2);
                    sum += s / 32768.0f;
                }
                mono[i] = sum / channels;
            }
            // Linear resample to 16 kHz.
            size_t n = (size_t)((double)frames * hyp::asr::sample_rate / rate);
            out.resize(n);
            for (size_t i = 0; i < n; i++) {
                double src = (double)i * rate / hyp::asr::sample_rate;
                size_t k = (size_t)src;
                double f = src - k;
                float a = mono[std::min(k, frames - 1)], c = mono[std::min(k + 1, frames - 1)];
                out[i] = (float)(a + (c - a) * f);
            }
            return true;
        }
        pos += size_t(8) + size + (size & 1);
    }
    return false;
}
