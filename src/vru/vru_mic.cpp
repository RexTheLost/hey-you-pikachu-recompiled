// Microphone input for the emulated VRU.
//
// Flow (mirrors the real VRU's push-to-talk):
//  1. The game listens (osVoiceStartReadData -> mic_listen_start(), usually because Z
//     is held, but sometimes on its own) and the player holds Z (mic_talk_update):
//     we start keeping the captured audio (plus ~0.3 s from before, so the first
//     syllable isn't lost).
//  2. End the utterance after a pause, even if Z is still down. The game
//     can continue polling BUSY after release while the last syllable finishes.
//  3. Only a fresh game listen can consume another word during the same press.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <condition_variable>
#include <cstdio>
#include <cctype>
#include <deque>
#include <fstream>
#include <mutex>
#include <thread>

#include "SDL.h"

#include "hyp_asr.h"
#include "hyp_trace.h"
#include "hyp_vru.h"
#include "speech_endpoint.h"
#include "speech_preview.h"

namespace {
    using clock_type = std::chrono::steady_clock;
    constexpr int rate = hyp::asr::sample_rate;
    constexpr size_t preroll_samples = rate * 3 / 10;
    using Endpoint = hyp::vru::SpeechEndpoint;
    constexpr size_t block = rate * Endpoint::frame_ms / 1000;

    enum class State { Idle, Recording, Recognizing, Delivering };

    std::mutex mutex;
    std::condition_variable wake;
    State state = State::Idle;
    hyp::vru::ListenSession active_session{}, recording_session{};
    uint64_t job_id = 0;
    hyp::vru::SpeechPreview pending_preview;
    clock_type::time_point recognition_deadline;
    SDL_AudioDeviceID device = 0;
    std::string device_name;
    std::atomic<hyp::vru::MicStatus> status = hyp::vru::MicStatus::NoModel;

    std::deque<float> preroll;
    std::vector<float> utterance;
    size_t quiet_lead = 0;          // captured context eligible for a keyword alignment retry
    std::vector<float> partial_block;
    Endpoint endpoint;
    bool heard_speech = false;
    bool voice_detected = false;   // the voice detector fired (not just a long press)
    clock_type::time_point release_deadline;
    bool finishing = false;
    bool recording_timed_out = false;
    float peak_rms = 0.0f;         // loudest 10 ms block of the current utterance
    bool reopen_requested = false; // reopen the capture device (recognizer thread, without the lock)
    std::vector<float> injected;   // test audio for the next utterance

    FILE* voice_log_file = nullptr;
    std::mutex log_mutex;
    bool talk_was_pressed = false;
    clock_type::time_point talk_pressed_since;
    bool warned_not_listening = false;
    bool armed = false;            // the game is listening for a spoken word
    bool listen_used = false;      // one recording per game listen, even if Z stays down
    bool answered_this_press = false;

    std::mutex heard_mutex;
    std::string last_heard;
    clock_type::time_point last_heard_time;

    void set_heard(const std::string& s) {
        std::lock_guard lock{ heard_mutex };
        last_heard = s;
        last_heard_time = clock_type::now();
    }

    void finish_recording();

    // Voice activity on one analysis block (under the lock).
    void analyze_block(const float* s, size_t n) {
        double sum = 0;
        for (size_t i = 0; i < n; i++) sum += (double)s[i] * s[i];
        float rms = (float)std::sqrt(sum / (double)n);
        if (state != State::Recording) {
            endpoint.observe(rms);
            return;
        }
        peak_rms = std::max(peak_rms, rms);
        const auto event = endpoint.step(rms);
        if (pending_preview.observe(endpoint, event, rms, utterance.size())) wake.notify_one();
        switch (event) {
        case Endpoint::Event::Onset:
            heard_speech = voice_detected = true;
            break;
        case Endpoint::Event::Complete:
            finish_recording();
            break;
        case Endpoint::Event::Cancel:
            // After a rejected onset the device can hear a fresh word on this listen.
            utterance.clear();
            preroll.clear();
            quiet_lead = 0;
            peak_rms = 0;
            heard_speech = voice_detected = false;
            if (finishing) state = State::Idle;
            break;
        case Endpoint::Event::None:
            // A quiet hold must not use up the speech budget.
            if (!endpoint.busy && utterance.size() >= rate) {
                utterance.assign(preroll.begin(), preroll.end());
                quiet_lead = 0;
            }
            break;
        }
    }

    std::atomic_bool java_restart{ false }; // Android: ask the app's AudioRecord to restart
    std::atomic_bool duck_audio{ false };   // Talk held or an utterance in progress: game sound turned down
    size_t skip_left = 0;                   // phones: samples still to drop at the start of a recording

    void feed_samples(const float* s, size_t n) {
        std::lock_guard lock{ mutex };
        for (size_t i = 0; i < n; i++) {
            if (state == State::Recording && skip_left > 0) {
                skip_left--;              // neither recorded nor counted by the voice detector
                continue;
            }
            preroll.push_back(s[i]);
            if (preroll.size() > preroll_samples) preroll.pop_front();
            if (state == State::Recording) utterance.push_back(s[i]);
            partial_block.push_back(s[i]);
            if (partial_block.size() == block) {
                analyze_block(partial_block.data(), block);
                partial_block.clear();
            }
        }
    }

    void SDLCALL capture_callback(void*, Uint8* stream, int len) {
        feed_samples(reinterpret_cast<const float*>(stream), (size_t)len / sizeof(float));
    }

    void open_device() {
        if (device != 0) SDL_CloseAudioDevice(device);
        SDL_AudioSpec want{};
        want.freq = rate;
        want.format = AUDIO_F32;
        want.channels = 1;
        want.samples = 512;
        want.callback = capture_callback;
        device = SDL_OpenAudioDevice(device_name.empty() ? nullptr : device_name.c_str(), 1, &want, nullptr, 0);
        if (device == 0) {
            hyp::vru::voice_log("[mic] could not open '%s': %s\n", device_name.c_str(), SDL_GetError());
            if (status != hyp::vru::MicStatus::NoModel && status != hyp::vru::MicStatus::Loading) {
                status = hyp::vru::MicStatus::NoMicrophone;
            }
            return;
        }
        SDL_PauseAudioDevice(device, 0);
        hyp::vru::voice_log("[mic] capturing from '%s'\n", device_name.empty() ? "(default)" : device_name.c_str());
    }

    // Close and reopen the capture device; call WITHOUT holding the lock.
    void reopen_device(const std::string& name) {
#ifdef __ANDROID__
        // Android: never close/reopen SDL's capture device. Its audio pause/resume locks race with it,
        // and since 0.10 every version that reopened (or replaced) the microphone crackled. SDL itself
        // stops and restarts the stream around the background.
        (void)name;
        hyp::vru::voice_log("[mic] got only silence from the microphone (not reopened on Android)\n");
        return;
#endif
        SDL_AudioDeviceID old = device;
        if (old != 0) SDL_CloseAudioDevice(old);
        SDL_AudioSpec want{};
        want.freq = rate;
        want.format = AUDIO_F32;
        want.channels = 1;
        want.samples = 512;
        want.callback = capture_callback;
        SDL_AudioDeviceID d = SDL_OpenAudioDevice(name.empty() ? nullptr : name.c_str(), 1, &want, nullptr, 0);
        {
            std::lock_guard lock{ mutex };
            device = d;
            preroll.clear();
            partial_block.clear();
            endpoint = {};
            if (d == 0) status = hyp::vru::MicStatus::NoMicrophone;
            else if (status == hyp::vru::MicStatus::NoMicrophone) status = hyp::vru::MicStatus::Ready;
        }
        if (d == 0) {
            hyp::vru::voice_log("[mic] could not reopen the microphone: %s\n", SDL_GetError());
            return;
        }
        SDL_PauseAudioDevice(d, 0);
        hyp::vru::voice_log("[mic] microphone reopened\n");
    }

    // On a miss, list what the game was listening for (once per dictionary).
    void log_dictionary(const std::vector<hyp::vru::DictionaryWord>& words) {
        static std::string last;
        std::string list;
        std::string seen = "|";
        for (const auto& w : words) {
            if (seen.find("|" + w.display + "|") != std::string::npos) continue;
            seen += w.display + "|";
            list += (list.empty() ? "" : ", ") + w.display;
        }
        if (list == last) return;
        last = list;
        hyp::vru::voice_log("[mic] the game was listening for %zu words: %s\n", words.size(), list.c_str());
    }

    // Troubleshooting: HYP_MIC_SAVE=<folder> keeps every utterance as a WAV file.
    std::mutex clip_dir_mutex;
    std::string clip_dir = std::getenv("HYP_MIC_SAVE") ? std::getenv("HYP_MIC_SAVE") : ""; // "" = don't keep clips

    void save_clip(const std::vector<float>& audio, const std::string& text) {
        std::string dir;
        {
            std::lock_guard lock{ clip_dir_mutex };
            dir = clip_dir;
        }
        if (dir.empty()) return;
        static int count = 0;
        std::string name;
        for (char c : text) if (std::isalnum((unsigned char)c) || c == ' ') name += c == ' ' ? '_' : c;
        if (name.size() > 40) name.resize(40);
        std::filesystem::create_directories(dir);
        char file[64];
        std::snprintf(file, sizeof(file), "%03d", count++);
        std::ofstream out(std::filesystem::path(dir) / (std::string(file) + name + ".wav"), std::ios::binary);
        auto put32 = [&](uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
        auto put16 = [&](uint16_t v) { out.write(reinterpret_cast<const char*>(&v), 2); };
        uint32_t bytes = (uint32_t)audio.size() * 2;
        out.write("RIFF", 4); put32(36 + bytes); out.write("WAVEfmt ", 8);
        put32(16); put16(1); put16(1); put32(rate); put32(rate * 2); put16(2); put16(16);
        out.write("data", 4); put32(bytes);
        for (float s : audio) put16((uint16_t)(int16_t)std::clamp(s * 32767.0f, -32768.0f, 32767.0f));
    }

    // Ends the recording and moves to recognition (under the lock).
    void finish_recording() {
        if (state != State::Recording) return;
        // Even if the voice detector never fired, a deliberate press (0.4 s+) with any
        // sound above the background still goes to the recognizer.
#ifdef __ANDROID__
        bool held_long = utterance.size() >= size_t(rate * 4 / 10);   // no pre-roll on phones
#else
        bool held_long = utterance.size() >= preroll_samples + rate * 4 / 10;
#endif
        if (!heard_speech && (endpoint.cancelled || answered_this_press)) {
            // A fresh, empty listen after a successful send is normal. Do
            // not diagnose a dead microphone or submit the last word again.
            state = State::Idle;
            utterance.clear();
            return;
        }
        if (!heard_speech && held_long && peak_rms > std::max(0.002f, endpoint.background * 1.5f)) heard_speech = true;
        if (!heard_speech) {
            // Nothing said: let the game stop listening on its own. Say why, as far as we can tell.
            float loudest_sample = 0.0f;
            for (float v : utterance) loudest_sample = std::max(loudest_sample, std::fabs(v));
            double held = std::chrono::duration<double>(clock_type::now() - talk_pressed_since).count();
            hyp::vru::voice_log("[mic] no speech heard (loudest %.4f, background %.4f, peak sample %.5f, held %.2f s)\n",
                                peak_rms, endpoint.background, loudest_sample, held);
            if (loudest_sample < 0.0001f) {
                // Pure digital silence: the system is blocking the microphone (access switched off,
                // another app recording, or the recording went stale). Reopen it for the next try.
#ifdef __ANDROID__
                set_heard("(the microphone sent no sound - is microphone access on? Try again)");
#else
                set_heard("(the microphone sent no sound - is the right microphone selected?)");
#endif
                reopen_requested = true;
                wake.notify_all();
            } else if (!held_long) {
                set_heard("(let go too soon - hold TALK the whole time you speak)");
            } else {
#ifdef __ANDROID__
                set_heard("(too quiet - speak up, close to the bottom of the phone)");
#else
                set_heard("(nothing - is the right microphone selected?)");
#endif
            }
            state = State::Idle;
            utterance.clear();
            return;
        }
        preroll.clear();
        recognition_deadline = clock_type::now() + std::chrono::seconds(3);
        state = State::Recognizing;
        wake.notify_all();
    }

    // Called with the capture lock. A late result must never satisfy the next press.
    void check_deadline(clock_type::time_point now) {
        if (state != State::Recognizing || now < recognition_deadline) return;
        state = State::Idle;
        recording_timed_out = true;
        utterance.clear();
        hyp::vru::voice_log("[mic] recognition timed out after 3 s, releasing Z\n");
        set_heard("(speech recognition timed out - try again)");
    }

    void recognizer_thread() {
        hyp::asr::Result preview;
        uint64_t preview_job = 0;
        size_t preview_size = 0;
        bool unique_hit = false;
        for (;;) {
            std::vector<float> audio;
            uint64_t current_job;
            hyp::vru::ListenSession session;
            bool had_voice = false;
            bool predict = false, reuse = false;
            size_t lead = 0;
            float context_limit = 0;
            {
                std::unique_lock lock{ mutex };
                wake.wait(lock, [] {
                    if (pending_preview.pending && state == State::Recording) return true;
                    return reopen_requested || state == State::Recognizing;
                });
                if (reopen_requested) {
                    reopen_requested = false;
                    std::string name = device_name;
                    lock.unlock();               // closing joins the capture thread, which takes the lock
                    reopen_device(name);
                    continue;
                }
                current_job = job_id;
                session = recording_session;
                predict = state == State::Recording;
                pending_preview.pending = false;
                if (predict) {
                    audio.assign(utterance.begin(), utterance.begin() + pending_preview.start);
                } else {
                    reuse = pending_preview.can_reuse(endpoint, job_id, preview_job, preview_size,
                                                     unique_hit, utterance);
                    audio.swap(utterance);
                }
                had_voice = voice_detected;
                lead = quiet_lead;
                context_limit = peak_rms * 0.04f;
            }

            if (predict)
                audio.resize(audio.size() + hyp::vru::SpeechPreview::tail_samples, 0.f);
            else
                hyp::vru::voice_log("[mic] recognizing %.2f s audio\n", audio.size() / double(rate));
            auto words = hyp::vru::dictionary();
            auto records = hyp::vru::active_records(session);
            std::vector<vru_kws::Entry> entries;
            if (records.size() == words.size()) {
                for (size_t i = 0; i < words.size(); ++i)
                    entries.push_back({words[i].name, std::move(records[i])});
            }
            auto r = reuse ? preview : hyp::asr::recognize(audio, entries);
            // Zipformer's chunk alignment can change a borderline detection.
            // Only retry misses, and never drop context containing speech.
            if (!predict && r.index < 0 && had_voice && lead && audio.size() > lead &&
                std::all_of(audio.begin(), audio.begin() + lead,
                            [context_limit](float x) { return std::abs(x) <= context_limit; })) {
                std::vector<float> trimmed(audio.begin() + lead, audio.end());
                auto retry = hyp::asr::recognize(trimmed, entries);
                retry.seconds += r.seconds;
                r = std::move(retry);
            }
            if (predict) {
                // The same word can be registered in different slots. For those
                // words retain the exact slot selected from the real tail.
                unique_hit = r.index >= 0 && size_t(r.index) < words.size() &&
                    std::count_if(words.begin(), words.end(), [&](const auto& w) {
                        return w.display == words[r.index].display;
                    }) == 1;
                preview_job = current_job;
                preview_size = audio.size();
                preview = std::move(r);
                continue;
            }
            if (reuse) hyp::vru::voice_log("[mic] confirmed quiet tail, reused provisional decode\n");
            if (r.index >= 0 && r.index < (int)words.size()) r.text = words[r.index].display;
            save_clip(audio, r.text);

            {
                std::lock_guard lock{ mutex };
                check_deadline(clock_type::now());
                if (state != State::Recognizing || job_id != current_job) {
                    hyp::vru::voice_log("[mic] discarded expired recognition result\n");
                    continue;
                }
                // Claim the result before releasing the mic lock to queue it in the VRU.
                state = State::Delivering;
            }
            // A weak but deliberate press can still produce a valid keyword.
            bool blank = !had_voice && r.index < 0;
            bool submitted = !blank && r.index < (int)words.size() &&
                             hyp::vru::submit_mic_result(session, r.index);
            if (!blank && !submitted) {
                hyp::vru::voice_log("[mic] ignored stale session or dictionary\n");
            } else if (blank) {
                hyp::vru::voice_log("[mic] no words recognized (%.2f s audio)\n", audio.size() / (double)rate);
                set_heard("(nothing)");
            } else if (r.index >= 0) {
                hyp::vru::voice_log("[mic] heard \"%s\" -> %s (score %.2f, %.2f s audio, %.2f s)\n", r.text.c_str(),
                            words[r.index].name.c_str(), r.score, audio.size() / (double)rate, r.seconds);
                set_heard(words[r.index].display);
            } else {
                hyp::vru::voice_log("[mic] heard \"%s\" -> no match (best %.2f, %.2f s)\n", r.text.c_str(), r.score, r.seconds);
                log_dictionary(words);
                set_heard(r.text.empty() ? "?" : "? (" + r.text + ")");
            }
            std::lock_guard lock{ mutex };
            state = State::Idle;
            if (submitted && talk_was_pressed) answered_this_press = true;
            if (submitted && active_session.id == session.id) armed = false; // the game ends this listen when it takes the result
        }
    }
}

void hyp::vru::voice_log(const char* fmt, ...) {
    char line[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    std::lock_guard lock{ log_mutex };
    std::fputs(line, stdout);
    if (voice_log_file != nullptr) {
        static const auto start = clock_type::now();
        std::fprintf(voice_log_file, "%8.2f  %s", std::chrono::duration<double>(clock_type::now() - start).count(), line);
        std::fflush(voice_log_file);
    }
}

void hyp::vru::mic_init(const std::filesystem::path& model_path, const std::string& microphone) {
    {
        // model: <exe>/data/models/x.bin -> log: <exe>/data/voice.log
        std::lock_guard lock{ log_mutex };
        auto log_path = model_path.parent_path().parent_path() / "voice.log";
        std::error_code ec;
        std::filesystem::rename(log_path, log_path.parent_path() / "voice_prev.log", ec); // keep the last session's
        voice_log_file = std::fopen(log_path.string().c_str(), "w");
    }
    {
        std::lock_guard lock{ mutex };
        device_name = microphone;
    }
    status = MicStatus::Loading;
    std::thread([model_path] {
        if (!std::filesystem::exists(model_path)) {
            hyp::vru::voice_log("[mic] speech model not found: %s\n", model_path.string().c_str());
            status = MicStatus::NoModel;
            return;
        }
        auto start = clock_type::now();
        if (!hyp::asr::load_model(model_path)) {
            status = MicStatus::NoModel;
            return;
        }
        hyp::vru::voice_log("[mic] Zipformer KWS, single-thread inference per stream, up to 4 concurrent retries\n");
        hyp::vru::voice_log("[mic] speech model loaded in %.2f s\n", std::chrono::duration<double>(clock_type::now() - start).count());
        std::lock_guard lock{ mutex };
        open_device();
        status = device != 0 ? MicStatus::Ready : MicStatus::NoMicrophone; // was left at Loading on failure
        std::thread(recognizer_thread).detach();
    }).detach();
}

void hyp::vru::mic_set_device(const std::string& microphone) {
    std::lock_guard lock{ mutex };
    device_name = microphone;
    if (status == MicStatus::Ready || status == MicStatus::NoMicrophone) {
        open_device();
        status = device != 0 ? MicStatus::Ready : MicStatus::NoMicrophone;
    }
}

void hyp::vru::mic_feed(const float* samples, size_t count) {
    feed_samples(samples, count);
}

bool hyp::vru::mic_take_restart() {
    return java_restart.exchange(false);
}

void hyp::vru::mic_reopen() {
    std::lock_guard lock{ mutex };
    if (status != MicStatus::Ready && status != MicStatus::NoMicrophone) return; // not started yet
    reopen_requested = true;
    wake.notify_all();
}

hyp::vru::MicStatus hyp::vru::mic_status() {
    return status;
}

namespace {
    // Begin an utterance (under the lock).
    void start_recording() {
        ++job_id;
        pending_preview = {};
        quiet_lead = 0;
#ifdef __ANDROID__
        // No pre-roll on phones: the 0.3 s before the press is the game's own sound at full volume
        // (the speaker is beside the microphone). The first 0.35 s after the press still has game
        // sound draining from the output queue (and the game's own listening sound): skip it too.
        utterance.clear();
        skip_left = rate * 35 / 100;
#else
        utterance.assign(preroll.begin(), preroll.end());
        quiet_lead = utterance.size();
#endif
        heard_speech = false;
        voice_detected = false;
        partial_block.clear();
        endpoint.reset();
        finishing = false;
        recording_timed_out = false;
        peak_rms = 0.0f;
        recording_session = active_session;
        state = State::Recording;
        if (!injected.empty()) { // test audio: the whole utterance is already here
            quiet_lead = 0;
            utterance.swap(injected);
            injected.clear();
            heard_speech = true;
            voice_detected = true;
            finish_recording();
        }
    }
}

void hyp::vru::mic_listen_start(ListenSession session) {
    // Recording starts on the player's Z press (mic_talk_update), not here: the game
    // also starts listening on its own (e.g. after throwing an item) without Z held.
    std::lock_guard lock{ mutex };
    active_session = session;
    armed = true;
    recording_timed_out = false;
    listen_used = false;
    if (talk_was_pressed && state == State::Idle && status == MicStatus::Ready) {
        listen_used = true;
        start_recording();
        hyp::vru::voice_log("[mic] recording (Z was already held)\n");
    }
}


void hyp::vru::mic_inject(std::vector<float> pcm) {
    std::lock_guard lock{ mutex };
    injected = std::move(pcm);
}

void hyp::vru::mic_listen_stop() {
    std::lock_guard lock{ mutex };
    armed = false;
    if (state == State::Recording || state == State::Recognizing) { // the game gave up listening; drop the recording
        state = State::Idle;
        utterance.clear();
    }
}

bool hyp::vru::mic_talk_update(bool talk_pressed) {
    // Holding Z while the game isn't listening (mic icon crossed out) does nothing in
    // the game; say so once per press so it doesn't look like the microphone failed.
    bool game_listening = hyp::vru::listening();
    std::lock_guard lock{ mutex };
    auto now = clock_type::now();
    check_deadline(now);
    if (talk_pressed && !talk_was_pressed) {
        talk_pressed_since = now;
        warned_not_listening = false;
        answered_this_press = false;
        if (state == State::Recording && finishing) finish_recording();
        hyp::vru::voice_log("[mic] Z pressed (game listening: %s)\n", game_listening ? "yes" : "no");
    } else if (!talk_pressed && talk_was_pressed) {
        hyp::vru::voice_log("[mic] Z released after %.2f s\n", std::chrono::duration<double>(now - talk_pressed_since).count());
    }
    talk_was_pressed = talk_pressed;
    if (talk_pressed && !listen_used && armed && game_listening && state == State::Idle && status == MicStatus::Ready) {
        listen_used = true;
        start_recording();
        hyp::vru::voice_log("[mic] recording\n");
    }
    if (talk_pressed && !listen_used && !game_listening && state == State::Idle && !warned_not_listening &&
        now - talk_pressed_since > std::chrono::milliseconds(600)) {
        warned_not_listening = true;
        hyp::vru::voice_log("[mic] Z is held, but the game isn't listening for words right now\n");
        set_heard("(Pikachu isn't listening right now)");
    }
    if (state == State::Recording && !talk_pressed) {
        if (!voice_detected) {
            finish_recording();
        } else if (!finishing) {
            // Bound post-release capture even if the microphone goes stale.
            finishing = true;
            release_deadline = now + std::chrono::milliseconds(900);
        } else if (now >= release_deadline) {
            finish_recording();
        }
    }
    // On a phone the speaker is right beside the microphone: the game's own music and voices got
    // into the recording and were "heard" as words. Turn the game down while Talk is held.
    duck_audio = talk_pressed || state == State::Recording;
    // BUSY itself keeps the game polling after release. The weak-input
    // fallback still needs a synthetic hold when there was no onset.
    return state != State::Idle && !voice_detected;
}

hyp::vru::VoiceStatus hyp::vru::mic_voice_status() {
    std::lock_guard lock{ mutex };
    check_deadline(clock_type::now());
    if (!armed) return VoiceStatus::Ready;
    if (recording_timed_out || endpoint.cancelled) return VoiceStatus::Cancel;
    if (state != State::Idle && voice_detected) return VoiceStatus::Busy;
    return VoiceStatus::Start;
}

void hyp::vru::mic_set_clip_dir(const std::string& dir) {
    std::lock_guard lock{ clip_dir_mutex };
    clip_dir = dir;
    hyp::vru::voice_log("[mic] keeping recordings: %s\n", dir.empty() ? "no" : "yes (live log)");
}

bool hyp::vru::mic_duck_audio() {
#ifdef __ANDROID__
    return duck_audio.load();
#else
    return false; // PC: headsets and desk speakers; keep the sound as it was
#endif
}

void hyp::vru::mic_notice(const std::string& text) {
    set_heard(text);
}

std::string hyp::vru::mic_last_heard(double max_age_seconds) {
    std::lock_guard lock{ heard_mutex };
    if (last_heard.empty() || clock_type::now() - last_heard_time > std::chrono::duration<double>(max_age_seconds)) return "";
    return last_heard;
}
