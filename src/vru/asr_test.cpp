// asr_test <model-directory> <wav> "phrase" "phrase" ...
// Runs the VRU recognizer on a WAV file (any rate, 16-bit PCM, mono or stereo).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "hyp_asr.h"

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: asr_test <model-directory> <file.wav> phrase...\n");
        return 2;
    }
    std::vector<vru_kws::Entry> phrases;
    for (int i = 3; i < argc; i++) phrases.push_back({argv[i], {}});
    std::vector<float> pcm;
    if (!hyp::asr::read_wav(argv[2], pcm)) { std::fprintf(stderr, "can't read %s\n", argv[2]); return 1; }
    if (!hyp::asr::load_model(argv[1])) return 1;
    auto r = hyp::asr::recognize(pcm, phrases);
    std::printf("slot %d: %s (coverage %.2f, %.2fs)\n", r.index,
                r.index >= 0 ? r.text.c_str() : "(no match)", r.score, r.seconds);
    return 0;
}
