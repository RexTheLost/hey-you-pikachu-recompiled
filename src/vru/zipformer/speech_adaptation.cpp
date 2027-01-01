#include "speech_adaptation.h"
#include <algorithm>
#include <cmath>
#include <cctype>
#include <sstream>
#include <string_view>
#include <unordered_map>

namespace vru_kws::detail {
namespace {
using namespace std;
using Phones = vector<string>;

// Apply one consistent sound change or a combination across the utterance.
// These seven patterns bound growth independently of the number of syllables.
enum Change { Dental = 1, Glide = 2, Stop = 4, Fricative = 8 };

string_view substitute(string_view p, unsigned pattern) {
    if ((pattern & Glide) && (p == "R" || p == "L"))
        return "W";
    if (pattern & Dental) {
        if (p == "TH")
            return "S";
        if (p == "DH")
            return "Z";
    }
    if (pattern & (Stop | Fricative)) {
        if (p == "SH")
            return "S";
        if (p == "ZH")
            return "Z";
        if (p == "CH")
            return pattern & Stop ? "T" : "T S";
        if (p == "JH")
            return pattern & Stop ? "D" : "Z";
    }
    return p;
}

string join(const Phones &phones, unsigned pattern = 0) {
    string text;
    for (const auto &phone : phones) {
        if (phone.empty())
            continue;
        if (!text.empty())
            text += ' ';
        text += substitute(phone, pattern);
    }
    return text;
}
} // namespace

vector<Pronunciation> sound_variants(span<const Pronunciation> originals) {
    constexpr size_t blocked = static_cast<size_t>(-1);
    vector<pair<Phones, size_t>> source;
    unordered_map<string, size_t> owner;
    for (const auto &[text, slot] : originals) {
        istringstream in(text);
        Phones phones;
        for (string p; in >> p;)
            if (p.front() != ':' && p.front() != '#')
                phones.push_back(p);
        if (owner.emplace(join(phones), blocked).second && phones.size() >= 3)
            source.emplace_back(std::move(phones), slot);
    }
    vector<Pronunciation> variants;
    for (auto &[phones, slot] : source) {
        auto add = [&](string candidate) {
            auto [it, fresh] = owner.emplace(candidate, slot);
            if (fresh)
                variants.emplace_back(std::move(candidate), slot);
            else if (it->second != slot)
                it->second = blocked;
        };
        constexpr unsigned patterns[] = {Dental,
                                         Glide,
                                         Dental | Stop,
                                         Dental | Stop | Glide,
                                         Dental | Glide,
                                         Dental | Fricative,
                                         Dental | Fricative | Glide};
        for (unsigned pattern : patterns)
            add(join(phones, pattern));
        // A post-vocalic R can weaken. Keep at least three phones and
        // limit expansion of long inputs to one extra form per sound.
        for (size_t i = 0; i < phones.size(); ++i) {
            if (phones.size() > 3 && phones[i] == "ER0") {
                phones[i] = "AH0";
                add(join(phones));
                phones[i] = "ER0";
            } else if (phones.size() > 3 && i && phones[i] == "R" && isdigit((unsigned char)phones[i - 1].back())) {
                phones[i].clear();
                add(join(phones));
                phones[i] = "R";
            }
        }
    }
    // Never override a canonical pronunciation or guess between two slots.
    erase_if(variants, [&](const auto &p) { return owner.at(p.first) == blocked; });
    return variants;
}

vector<float> compress_speech(span<const float> input) {
    // Waveform-similarity overlap-add. Advance 34 ms for each 20 ms of
    // output. Search +/-6 ms for the best phase alignment at each splice.
    constexpr size_t hop = 320, advance = 544, radius = 96;
    if (input.size() < 2 * hop)
        return {input.begin(), input.end()};
    vector<float> padded(input.begin(), input.end());
    padded.resize(input.size() + 2 * hop);
    vector<float> out(input.begin(), input.begin() + hop);
    out.reserve(input.size());
    size_t prev = hop;
    for (size_t target = advance; target <= input.size(); target += advance) {
        double best = -1e30;
        size_t next = target;
        for (size_t pos = target - radius; pos <= target + radius; ++pos) {
            double dot = 0, energy = 0;
            for (size_t j = 0; j < hop; ++j) {
                const double v = padded[pos + j];
                dot += v * padded[prev + j];
                energy += v * v;
            }
            const double score = dot / sqrt(max(1e-10, energy));
            if (score > best) {
                best = score;
                next = pos;
            }
        }
        for (size_t j = 0; j < hop; ++j) {
            const double mix = double(j) / hop;
            out.push_back(float(padded[prev + j] * (1 - mix) + padded[next + j] * mix));
        }
        prev = next + hop;
    }
    return out;
}
} // namespace vru_kws::detail
