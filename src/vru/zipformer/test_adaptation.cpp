#include "speech_adaptation.h"
#include <algorithm>
#include <cmath>
#include <iostream>

using namespace vru_kws::detail;

int main() {
    // A pronunciation may belong only to the slot that generated it.
    const Pronunciation samples[] = {{"TH AE1 N :1.8 #0.12", 2}, {"DH OW1 R", 7}, {"CH AY1 L D", 5}, {"SH R IY1", 4},
                                     {"G R AE1 S", 9},           {"AA1 R K", 10}, {"HH EY1", 11}};
    const auto variants = sound_variants(samples);
    auto has = [&](const char *p, size_t slot) {
        return std::find(variants.begin(), variants.end(), Pronunciation{p, slot}) != variants.end();
    };
    if (!has("S AE1 N", 2) || !has("Z OW1 W", 7) || !has("T S AY1 W D", 5) || !has("S W IY1", 4) ||
        !has("G W AE1 S", 9) || has("AA1 K", 10))
        return 1;
    for (const auto &[text, slot] : variants)
        if (slot == 11 || text.find_first_of(":#") != std::string::npos)
            return 2;
    // Block both exact aliases and variants that would point to two competing slots.
    const Pronunciation occupied[] = {{"TH EY1 T", 0}, {"S EY1 T", 1}};
    if (!sound_variants(occupied).empty())
        return 3;
    const Pronunciation ambiguous[] = {{"R AE1 N", 0}, {"L AE1 N", 1}};
    if (!sound_variants(ambiguous).empty() || !sound_variants({}).empty())
        return 4;

    for (size_t n : {0, 1, 319, 320, 639, 640, 1088, 1089, 16000}) {
        const std::vector<float> silent(n);
        const auto result = compress_speech(silent);
        if (result.size() > n || !std::all_of(result.begin(), result.end(), [](float x) { return x == 0; }))
            return 5;
    }
    // A stable periodic signal should retain the same cycle length.
    std::vector<float> tone(16000);
    for (size_t i = 0; i < tone.size(); ++i)
        tone[i] = float(.5 * std::sin(i * 6.283185307179586 / 64.));
    auto shorter = compress_speech(tone);
    if (shorter.size() >= 11000 || shorter.size() < 9000)
        return 6;
    for (size_t i = 64; i + 640 < shorter.size(); ++i)
        if (!std::isfinite(shorter[i]) || std::abs(shorter[i] - shorter[i - 64]) > 1e-4f)
            return 7;
    std::cout << "Pronunciation conflicts and time compression passed\n";
}
