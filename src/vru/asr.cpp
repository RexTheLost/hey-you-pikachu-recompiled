#include "hyp_asr.h"
#include "vru_kws.h"
#include <chrono>
#include <cstdio>
#include <mutex>

namespace {
    std::mutex model_mutex;
    vru_kws::Recognizer* model = nullptr;
}

bool hyp::asr::load_model(const std::filesystem::path& path) {
    std::lock_guard lock{ model_mutex };
    try {
        // Register destruction after the runtime initializes its own statics.
        static vru_kws::Recognizer recognizer(path);
        model = &recognizer;
        return true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[mic] Zipformer initialization failed: %s\n", e.what());
        return false;
    }
}

bool hyp::asr::model_loaded() {
    std::lock_guard lock{ model_mutex };
    return bool(model);
}

hyp::asr::Result hyp::asr::recognize(const std::vector<float>& pcm, const std::vector<vru_kws::Entry>& entries) {
    auto start = std::chrono::steady_clock::now();
    std::lock_guard lock{ model_mutex };
    if (!model) return {};
    auto match = model->recognize(pcm, entries);
    auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    return { match.index, match.coverage, std::move(match.name), elapsed };
}
