#include "vru_kws.h"
#include "speech_adaptation.h"
#include <algorithm>
#include <atomic>
#include <exception>
#include <functional>
#include <system_error>
#include <thread>
#include <cctype>
#include <charconv>
#include <cmath>
#include <fstream>
#include <sherpa-onnx/c-api/c-api.h>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace vru_kws {
namespace {
using namespace std;
using Phones = unordered_map<string, vector<string>>;
string label(string s) {
    while (!s.empty() &&
           (isdigit((unsigned char)s.back()) || s.back() == '!' || s.back() == '?' || s.back() == '-'))
        s.pop_back();
    for (char &c : s)
        c = c == ' ' ? '-' : (char)toupper((unsigned char)c);
    return s;
}

void read_phones(Phones &table, const filesystem::path &file, bool append) {
    ifstream in(file);
    if (!in)
        throw runtime_error("Missing pronunciation file");
    string line;
    while (getline(in, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        auto i = line.find(' ');
        if (i == string::npos)
            throw runtime_error("Invalid pronunciation line");
        auto &choices = table[line.substr(0, i)];
        if (!append)
            choices.clear();
        choices.push_back(line.substr(i + 1));
    }
}

vector<string> pronunciations(const Phones &table, const string &word) {
    auto it = table.find(word);
    if (it != table.end())
        return it->second;
    istringstream parts(word);
    vector<string> variants{""};
    string part;
    while (getline(parts, part, '-')) {
        auto p = table.find(part);
        if (p == table.end())
            return {};
        vector<string> next;
        for (const auto &prefix : variants)
            for (const auto &phones : p->second)
                next.push_back(prefix.empty() ? phones : prefix + " " + phones);
        variants.swap(next);
    }
    return variants;
}

// Estimate the fundamental from voiced 40 ms frames. Reject weak or
// inconsistent periodicity instead of classifying noise as a high voice.
float pitch(span<const float> samples, float floor) {
    vector<int> periods;
    for (size_t pos = 0; pos + 640 <= samples.size(); pos += 320) {
        float x[640], mean = 0, energy = 0;
        for (float v : samples.subspan(pos, 640))
            mean += v;
        for (size_t i = 0; i < 640; ++i) {
            x[i] = samples[pos + i] - mean / 640;
            energy += x[i] * x[i];
        }
        if (energy < 640 * floor * floor)
            continue;
        float peak = .45f * energy;
        int period = 0;
        for (int lag = 36; lag <= 200; ++lag) {
            float sum = 0;
            for (int i = lag; i < 640; ++i)
                sum += x[i] * x[i - lag];
            if (sum > peak) {
                peak = sum;
                period = lag;
            }
        }
        if (period)
            periods.push_back(period);
    }
    if (periods.size() < 3)
        return 0;
    auto mid = periods.begin() + periods.size() / 2;
    nth_element(periods.begin(), mid, periods.end());
    return 16000.f / *mid;
}

vector<float> resample(span<const float> samples, double rate) {
    vector<float> out;
    out.reserve(size_t(samples.size() / rate) + 1);
    for (size_t n = 0; n * rate < samples.size(); ++n) {
        double pos = n * rate;
        size_t i = size_t(pos);
        double next = samples[min(i + 1, samples.size() - 1)];
        out.push_back(float(samples[i] + (next - samples[i]) * (pos - i)));
    }
    return out;
}

vector<float> frame_levels(span<const float> input) {
    vector<float> levels;
    levels.reserve(input.size() / 160);
    for (size_t i = 0; i + 160 <= input.size(); i += 160) {
        float sum = 0;
        for (float x : input.subspan(i, 160))
            sum += x * x;
        levels.push_back(sqrtf(sum / 160));
    }
    return levels;
}

// Two one-pole high-pass stages at 200 Hz, only used on quieter
// high voices. Reset both stages at every push-to-talk boundary.
vector<float> remove_rumble(span<const float> pcm) {
    constexpr double pole = .9244652503762558; // exp(-2*pi*200/16000)
    vector<float> filtered(pcm.begin(), pcm.end());
    for (int pass = 0; pass < 2; ++pass) {
        double prev = 0, y = 0;
        for (float &v : filtered) {
            y = pole * y + v - prev;
            prev = v;
            v = float(y);
        }
    }
    for (float &v : filtered)
        v = clamp(v * 4, -1.f, 1.f);
    return filtered;
}

// A retry can make later ones unnecessary, never earlier ones. Each
// stream owns its decoder state and writes to a separate result. Join
// all helpers before the caller reads results or releases the input.
struct RetryBatch {
    atomic<size_t> last{SIZE_MAX};
    vector<function<bool(size_t)>> jobs;

    bool cancelled(size_t i) const { return i > last.load(memory_order_relaxed); }

    void run() {
        if (jobs.empty())
            return;
        atomic<size_t> next{0};
        vector<exception_ptr> errors(jobs.size());
        auto work = [&] {
            while (true) {
                size_t i = next.fetch_add(1, memory_order_relaxed);
                if (i >= jobs.size() || cancelled(i))
                    return;
                try {
                    if (!jobs[i](i))
                        continue;
                } catch (...) {
                    errors[i] = current_exception();
                }
                size_t limit = last.load();
                while (i < limit && !last.compare_exchange_weak(limit, i)) {}
                return;
            }
        };
        // Keep each ONNX session single-threaded. Leave headroom for
        // rendering and audio, including a serial path on small hosts.
        const size_t lanes = min<size_t>(jobs.size(), clamp(thread::hardware_concurrency() / 2, 1u, 4u));
        vector<thread> helpers;
        helpers.reserve(lanes - 1);
        for (size_t i = 1; i < lanes; ++i) {
            try {
                helpers.emplace_back(work);
            } catch (const system_error &) {
                break; // Thread quota exhausted. Existing lanes drain the queue.
            }
        }
        work();
        for (auto &helper : helpers)
            helper.join();
        const auto winner = last.exchange(SIZE_MAX);
        jobs.clear();
        if (winner < errors.size() && errors[winner])
            rethrow_exception(errors[winner]);
    }
};

} // namespace

struct Recognizer::Impl {
    Phones phones, fallback, filtered;
    unique_ptr<const SherpaOnnxKeywordSpotter, decltype(&SherpaOnnxDestroyKeywordSpotter)> model{
        nullptr, SherpaOnnxDestroyKeywordSpotter};
};

Recognizer::Recognizer(const filesystem::path &data) : impl(make_unique<Impl>()) {
    if (filesystem::exists(data / "english.phone"))
        read_phones(impl->phones, data / "english.phone", false);
    if (filesystem::exists(data / "custom.phone"))
        read_phones(impl->phones, data / "custom.phone", false);
    if (filesystem::exists(data / "variants.phone"))
        read_phones(impl->phones, data / "variants.phone", true);
    if (filesystem::exists(data / "fallback.phone"))
        read_phones(impl->fallback, data / "fallback.phone", true);
    impl->filtered = impl->fallback;
    if (filesystem::exists(data / "filtered.phone"))
        read_phones(impl->filtered, data / "filtered.phone", true);
    auto path = [&](const char *name) {
        auto file = data / name;
        if (!filesystem::is_regular_file(file))
            throw runtime_error(string("Missing ") + name);
        auto utf = file.u8string();
        return string(utf.begin(), utf.end());
    };
    auto encoder = path("encoder.onnx"), decoder = path("decoder.onnx"), joiner = path("joiner.onnx");
    auto tokens = path("tokens.txt"), empty = path("empty.txt");
    if (filesystem::file_size(data / "empty.txt"))
        throw runtime_error("Base keyword file must be empty");
    SherpaOnnxKeywordSpotterConfig config{};
    config.feat_config.sample_rate = 16000;
    config.feat_config.feature_dim = 80;
    config.model_config.transducer.encoder = encoder.c_str();
    config.model_config.transducer.decoder = decoder.c_str();
    config.model_config.transducer.joiner = joiner.c_str();
    config.model_config.tokens = tokens.c_str();
    config.model_config.num_threads = 1;
    config.model_config.provider = "cpu";
    config.keywords_file = empty.c_str();
    config.max_active_paths = 8;
    config.keywords_score = 1.f;
    config.keywords_threshold = .25f;
    config.num_trailing_blanks = 15; // keep "Thunder" open for a possible suffix
    impl->model.reset(SherpaOnnxCreateKeywordSpotter(&config));
    if (!impl->model)
        throw runtime_error("Cannot load Zipformer");
}
Recognizer::~Recognizer() = default;

string Recognizer::keywords(span<const Entry> entries) const { return build_keywords(entries, Pass::Normal); }

string Recognizer::build_keywords(span<const Entry> entries, Pass pass) const {
    const bool retry = pass != Pass::Normal;
    const bool clean = pass == Pass::Filtered;
    string result;
    unordered_set<string> seen;
    vector<detail::Pronunciation> originals;
    auto add = [&](const string &phones, size_t i) {
        if (!phones.empty() && seen.insert(phones).second) {
            if (pass == Pass::Adaptive)
                originals.emplace_back(phones, i);
            result += phones;
            if (retry) {
                if (phones.find(':') == string::npos)
                    result += clean ? " :0.9" : " :1.8";
                if (phones.find('#') == string::npos)
                    result += clean ? " #0.18" : " #0.12";
            }
            result += " @" + to_string(i) + "\n";
        }
    };
    // Prefer an exact sound-unit slot if the same phones occur in the lexicon.
    for (size_t i = 0; i < entries.size(); ++i) {
        add(us_phones(entries[i].pattern), i);
    }
    for (size_t i = 0; i < entries.size(); ++i) {
        auto name = entries[i].name;
        if (!name.empty())
            for (const auto &p : pronunciations(impl->phones, label(name)))
                add(p, i);
        if (retry && !name.empty())
            for (const auto &p : pronunciations(clean ? impl->filtered : impl->fallback, label(name)))
                add(p, i);
    }
    if (pass == Pass::Adaptive) {
        for (const auto &[phones, slot] : detail::sound_variants(originals))
            result += phones + " :1.8 #0.12 @" + to_string(slot) + "\n";
    }
    return result;
}

Match Recognizer::recognize(span<const float> pcm, span<const Entry> entries) const {
    if (pcm.empty() || entries.empty())
        return {};
    auto levels = frame_levels(pcm);
    if (levels.empty())
        return {};
    const float peak = *max_element(levels.begin(), levels.end());
    if (peak < .00015f)
        return {};
    // Leave normal levels alone. Use a fixed gain for the whole utterance
    // so quiet gaps stay quiet. Skip steady signals and near-silence.
    vector<float> boosted;
    if (peak < .0125f) {
        const size_t quiet = count_if(levels.begin(), levels.end(), [&](float x) { return x < peak * .25f; });
        if (quiet * 5 < levels.size())
            return {};
        float gain = 1;
        while (gain < 128 && peak * gain < .035f)
            gain *= 2;
        boosted.assign(pcm.begin(), pcm.end());
        for (float &sample : boosted)
            sample = clamp(sample * gain, -1.f, 1.f);
        pcm = boosted;
        for (float &level : levels)
            level *= gain;
    }
    auto locate = [](span<const float> levels, float &floor) {
        if (levels.empty())
            return vector<float>{};
        floor = max(.001f, *max_element(levels.begin(), levels.end()) * .04f);
        vector<float> times;
        for (size_t i = 0; i < levels.size(); ++i)
            if (levels[i] > floor)
                times.push_back(i * .01f);
        return times;
    };
    float floor;
    const auto speech = locate(levels, floor);
    if (speech.size() < 5)
        return {};
    const string kw = keywords(entries);
    if (kw.empty())
        return {};
    const auto *m = impl->model.get();
    static constexpr float padding[19200] = {};
    struct Hit {
        Match match;
        int phones = 0;
        size_t uncovered = 0;
        bool ends_vowel = false;
        bool distinct_onsets = false;

        // Allow 200 ms outside a short keyword, but require at least
        // 65% of speech and avoid single-vowel guesses.
        bool strong() const {
            return match.coverage >= .80f || (phones >= 3 && match.coverage >= .65f && uncovered <= 20);
        }
    };
    RetryBatch batch;
    auto decode = [&](const string &kw, int lead, span<const float> input, float rate,
                      span<const float> speech, size_t job = 0) {
        Hit hit;
        const float offset = float(lead) / 16000;
        unique_ptr<const SherpaOnnxOnlineStream, decltype(&SherpaOnnxDestroyOnlineStream)> stream(
            SherpaOnnxCreateKeywordStreamWithKeywords(m, kw.c_str()), SherpaOnnxDestroyOnlineStream);
        auto *s = stream.get();
        if (!s)
            return hit;
        if (lead)
            SherpaOnnxOnlineStreamAcceptWaveform(s, 16000, padding, lead);
        SherpaOnnxOnlineStreamAcceptWaveform(s, 16000, input.data(), int32_t(input.size()));
        // Finish lookahead entirely in memory, with no extra wall-clock wait on Z release.
        SherpaOnnxOnlineStreamAcceptWaveform(s, 16000, padding, 19200);
        SherpaOnnxOnlineStreamInputFinished(s);
        while (!batch.cancelled(job) && SherpaOnnxIsKeywordStreamReady(m, s)) {
            SherpaOnnxDecodeKeywordStream(m, s);
            unique_ptr<const SherpaOnnxKeywordResult, decltype(&SherpaOnnxDestroyKeywordResult)> r(
                SherpaOnnxGetKeywordResult(m, s), SherpaOnnxDestroyKeywordResult);
            if (!r || !r->keyword || r->count <= 0 || !r->timestamps)
                continue;
            string_view key(r->keyword);
            size_t i = 0;
            auto parsed = from_chars(key.data(), key.data() + key.size(), i);
            if (parsed.ec != errc{} || parsed.ptr != key.data() + key.size() || i >= entries.size())
                continue;
            float first = r->timestamps[0] - (rate == 1.f ? .06f : .12f);
            // Timestamps mark onsets. A held final vowel can account for much
            // of a short word. English vowel tokens end in a stress digit.
            string_view lastPhone =
                r->tokens_arr && r->tokens_arr[r->count - 1] ? r->tokens_arr[r->count - 1] : "";
            bool held = r->count <= 4 && !lastPhone.empty() && isdigit((unsigned char)lastPhone.back());
            float last = r->timestamps[r->count - 1] + (rate == 1.f ? .12f : held ? .36f : .22f);
            auto covered = count_if(speech.begin(), speech.end(), [&](float t) {
                return t + offset >= first * rate && t + offset <= last * rate;
            });
            float coverage = float(covered) / speech.size();
            if (coverage > hit.match.coverage) {
                // Ignore timestamp padding when checking short, uncorroborated hits.
                const float span = r->timestamps[r->count - 1] - r->timestamps[0];
                const bool distinct = r->timestamps[0] * rate > offset && span * rate >= .20f;
                hit = {{int(i), coverage, entries[i].name}, r->count,
                       speech.size() - size_t(covered), held, distinct};
                if (size_t(covered) == speech.size())
                    break; // Ties retain the first hit. No later hit can improve it.
            }
        }
        return hit;
    };

    Match best = decode(kw, 0, pcm, 1, speech).match;
    if (best.coverage >= .5f)
        return best;

    // Queue independent streams only after a miss. A definite match
    // cancels lower-priority work. Weaker hits need ordered comparison.
    constexpr float requireStrong = 0.f;
    auto queue = [&](Hit &out, const string &words, int lead, span<const float> samples,
                     double rate, span<const float> times, float threshold = .80f) {
        batch.jobs.emplace_back([&, lead, samples, rate, times, threshold](size_t job) {
            if (rate == 1)
                out = decode(words, lead, samples, 1, times, job);
            else
                out = decode(words, lead, resample(samples, rate), float(rate), times, job);
            return threshold == requireStrong ? out.strong() : out.match.coverage >= threshold;
        });
    };

    Hit boundary, firstPitch, lower, near;
    if (speech.back() - speech.front() <= .75f)
        queue(boundary, kw, 1280, pcm, 1, speech, .60f);
    const float hz = pitch(pcm, floor);
    string pitched;
    if (hz >= 220) {
        pitched = build_keywords(entries, Pass::Pitch);
        queue(firstPitch, pitched, 0, pcm, .90, speech, requireStrong);
        queue(lower, pitched, 0, pcm, hz > 300 ? .80 : .75, speech, requireStrong);
        queue(near, pitched, 0, pcm, .98, speech, requireStrong);
    }

    const auto filtered = remove_rumble(pcm);
    float filteredFloor;
    const auto voiced = locate(frame_levels(filtered), filteredFloor);
    const auto high = voiced.size() < 8 ? 0.f : pitch(filtered, filteredFloor);
    Hit normal, retry, full, shifted;
    string cleanWords, adaptive;
    if (high >= 220 && *max_element(levels.begin(), levels.end()) <= .06f) {
        cleanWords = build_keywords(entries, Pass::Filtered);
        queue(normal, cleanWords, 2560, filtered, 1, voiced);
        if (voiced.front() >= .40f)
            queue(retry, cleanWords, 0, filtered, 1, voiced);
        else
            queue(retry, cleanWords, 2560, filtered, .75, voiced);
    }
    if (high >= 240) {
        adaptive = build_keywords(entries, Pass::Adaptive);
        queue(full, adaptive, 2560, filtered, 1, voiced);
        queue(shifted, adaptive, 2560, filtered, .85, voiced);
    }
    batch.run();

    // Preserve the serial decision order regardless of thread scheduling.
    if (boundary.match.coverage >= .60f)
        return boundary.match;
    if (boundary.match.coverage > best.coverage)
        best = boundary.match;
    if (hz >= 220) {
        const auto &candidate = firstPitch.match;
        if (firstPitch.strong() || (candidate.index == best.index && candidate.coverage >= .5f))
            return candidate;
        const bool verify = candidate.coverage >= .5f && firstPitch.phones > 3;
        if (verify) {
            auto confirm = decode(pitched, 0, resample(pcm, .95), .95f, speech).match;
            if (confirm.index == candidate.index && confirm.coverage >= .5f)
                return candidate.coverage > confirm.coverage ? candidate : confirm;
        }
        for (const auto &hit : {lower, near}) {
            const bool repeated = hit.match.index == best.index ||
                (verify && hit.match.index == candidate.index);
            if (hit.strong() || (repeated && hit.match.coverage >= .5f))
                return hit.match;
        }
        best = {};
    } else {
        best = {-1, best.coverage, {}};
    }
    for (const auto &hit : {normal, retry, full, shifted})
        if (hit.match.coverage >= .80f)
            return hit.match;
    if (high < 240)
        return best;

    // Find sustained speech, ignoring isolated transients at either end.
    levels = frame_levels(pcm);
    const float gate = max(.001f, .13f * *max_element(levels.begin(), levels.end()));
    size_t begin = levels.size(), end = 0;
    for (size_t i = 4; i + 4 < levels.size(); ++i) {
        if (count_if(levels.begin() + i - 4, levels.begin() + i + 5, [gate](float x) { return x > gate; }) >= 5) {
            begin = min(begin, i);
            end = i + 1;
        }
    }
    if (end <= begin + 10)
        return best;
    size_t first = (begin - min(begin, size_t(15))) * 160;
    size_t last = min(pcm.size(), (end + 15) * 160);
    // WSOLA shortens long syllables without raising pitch. Resampling
    // then lowers pitch without stretching them back to full duration.
    auto fast = detail::compress_speech(pcm.subspan(first, last - first));
    auto clean = remove_rumble(fast);
    const auto cleanTimes = locate(frame_levels(clean), floor);
    if (cleanTimes.size() < 8)
        return best;
    const auto fastTimes = locate(frame_levels(fast), floor);
    Hit compressed, natural;
    queue(compressed, adaptive, 2560, clean, .75, cleanTimes);
    if (fastTimes.size() >= 8)
        queue(natural, adaptive, 0, fast, .90, fastTimes);
    batch.run();
    if (compressed.match.coverage >= .80f || (compressed.phones >= 6 && compressed.strong()))
        return compressed.match;
    if (natural.phones >= 5 && natural.strong())
        return natural.match;
    // The vowel allowance can fill most of a short word. Require support
    // from the original timing for two phones or three ending in a vowel.
    const bool corroborated = natural.match.index == shifted.match.index && shifted.match.coverage >= .40f;
    if (natural.phones == 2 || (natural.phones == 3 && natural.ends_vowel))
        return corroborated && natural.match.coverage >= .60f ? natural.match : best;
    if (natural.phones >= 3 && natural.strong() && natural.distinct_onsets)
        return natural.match;
    return best;
}
} // namespace vru_kws
