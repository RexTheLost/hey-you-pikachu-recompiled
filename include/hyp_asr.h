#ifndef HYP_ASR_H
#define HYP_ASR_H

#include "vru_kws.h"
#include <filesystem>
#include <string>
#include <vector>

// Offline speech recognition for the active VRU slots.
namespace hyp::asr {
    constexpr int sample_rate = 16000; // input: mono float PCM at 16 kHz

    bool load_model(const std::filesystem::path& path);
    bool model_loaded();

    struct Result {
        int index = -1;        // into the phrase list; -1 = nothing close enough
        float score = 0.0f;    // fraction of speech covered by the keyword
        std::string text;      // matched label
        double seconds = 0.0;  // recognition time
    };

    Result recognize(const std::vector<float>& pcm, const std::vector<vru_kws::Entry>& entries);

    // 16-bit PCM WAV (any rate, mono or stereo) -> mono float at 16 kHz.
    bool read_wav(const std::filesystem::path& path, std::vector<float>& out);
}

#endif
