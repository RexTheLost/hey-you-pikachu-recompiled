#pragma once

#include <algorithm>
#include <cstddef>

// A streaming detector independent of the emulator, controller and recognizer.
// Feed one RMS measurement per 10 ms of mono PCM. Times follow captured audio,
// so neither render stalls nor the host's callback size advance the endpoint.
namespace hyp::vru {
    struct SpeechEndpoint {
        enum class Event { None, Onset, Complete, Cancel };
        static constexpr int frame_ms = 10;
        static constexpr int onset_frames = 40 / frame_ms;
        // A 420 ms gap survived the English VRU splice test. 450 ms split it.
        static constexpr int quiet_frames = 440 / frame_ms;
        static constexpr int limit_frames = 5000 / frame_ms;

        float background = 0.003f;
        float peak = 0;
        int voiced = 0;
        int silence = 0;
        int elapsed = 0;
        bool busy = false;
        bool cancelled = false;
        bool wait_for_quiet = false;

        void reset() {
            const float floor = background;
            *this = {};
            background = floor;
        }

        void observe(float rms) {
            // Follow falling noise quickly, but avoid treating speech as ambient.
            background += (rms < background ? 0.2f : 0.005f) * (rms - background);
        }

        Event step(float rms) {
            const float gate = std::min(std::max(0.003f, background * 2),
                                        std::max(0.00016f, background * 4));
            if (wait_for_quiet) {
                silence = rms <= gate ? silence + 1 : 0;
                if (silence >= quiet_frames) {
                    wait_for_quiet = false;
                    silence = 0;
                }
                return Event::None;
            }
            if (!busy) {
                if (rms <= gate) {
                    observe(rms);
                    voiced = 0;
                    peak = 0;
                    return Event::None;
                }
                peak = std::max(peak, rms);
                if (++voiced < onset_frames) return Event::None;
                busy = true;
                cancelled = false;
                elapsed = onset_frames;
                return Event::Onset;
            }

            // Retain soft syllables. A low, steady tail after a loud word must
            // not hold the detector open for the full recording limit.
            peak = std::max(peak, rms);
            if (rms > std::max(gate * 0.8f, peak * 0.04f)) {
                ++voiced;
                silence = 0;
            } else {
                ++silence;
            }
            ++elapsed;
            if (silence >= quiet_frames) {
                if (voiced >= 8) return Event::Complete;
                // A brief click or bump can trigger feedback without a word.
                reset();
                cancelled = true;
                return Event::Cancel;
            }
            if (elapsed >= limit_frames && !silence) {
                reset();
                cancelled = true;
                wait_for_quiet = true;
                return Event::Cancel;
            }
            return Event::None;
        }
    };
}
