#pragma once

#include "speech_endpoint.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace hyp::vru {
    // Schedule one provisional decode per pause. Capture continues until the
    // ordinary endpoint. All shared access is under the microphone lock.
    struct SpeechPreview {
        static constexpr int start_frames = 140 / SpeechEndpoint::frame_ms;
        static_assert(start_frames < SpeechEndpoint::quiet_frames);
        static constexpr size_t tail_samples =
            (SpeechEndpoint::quiet_frames - start_frames) * SpeechEndpoint::frame_ms * 16; // 16 kHz

        size_t start = 0;
        bool pending = false;

        bool observe(const SpeechEndpoint& detector, SpeechEndpoint::Event event, float rms, size_t samples) {
            // A late suffix or even a quiet block above -60 dBFS invalidates
            // the prediction. Keep every actual sample for a full decode.
            if (start && (!detector.silence || rms > 0.001f)) {
                start = 0;
                pending = false;
            }
            if (event != SpeechEndpoint::Event::None || !detector.busy ||
                detector.voiced < 8 || detector.silence != start_frames)
                return false;
            start = samples;
            pending = true;
            return true;
        }

        bool can_reuse(const SpeechEndpoint& detector, uint64_t job, uint64_t predicted_job,
                       size_t predicted_size, bool unique_hit, const std::vector<float>& audio) const {
            if (!start || job != predicted_job || predicted_size != audio.size() ||
                start + tail_samples != audio.size() || detector.silence != SpeechEndpoint::quiet_frames)
                return false;
            // Misses and duplicate labels need the exact input. The usual
            // alignment retry can still run on a miss after capture finishes.
            return unique_hit || std::all_of(audio.begin() + start, audio.end(),
                                             [](float sample) { return sample == 0.f; });
        }
    };
}
