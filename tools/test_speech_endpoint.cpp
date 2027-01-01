// Standalone C++17 test. No ROM, model, emulator or audio device required.
#include "../src/vru/speech_endpoint.h"
#include "../src/vru/speech_preview.h"
#include <cstdio>
#include <cstdlib>

using Detector = hyp::vru::SpeechEndpoint;
using Event = Detector::Event;

static void expect(bool condition, const char* test) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", test);
        std::exit(1);
    }
}

int main() {
    Detector d;
    auto feed = [&](int ms, float rms, Event expected = Event::None) {
        for (int i = 0; i < ms; i += Detector::frame_ms) {
            auto event = d.step(rms);
            expect(event == (i + Detector::frame_ms == ms ? expected : Event::None),
                   "unexpected event or event timing");
        }
    };
    auto speak = [&] {
        feed(40, .1f, Event::Onset);
        feed(300, .1f);
    };
    for (int gap : {0, 200, 400, 420, 450, 480, 510, 540, 600, 800}) {
        d.reset();
        feed(12000, .001f);
        expect(!d.busy && !d.cancelled, "idle stays ready to listen");
        speak();
        if (gap <= 420) {
            feed(gap, .001f);
            expect(d.busy, "short gap should not split the word");
            feed(220, .08f);
        }
        feed(440, .001f, Event::Complete);
    }
    d.reset();
    feed(20, .1f);
    feed(500, 0);
    expect(!d.busy, "isolated click");
    feed(40, .1f, Event::Onset);
    feed(440, 0, Event::Cancel);
    expect(d.cancelled && !d.busy, "short false start");
    speak();
    expect(d.busy && !d.cancelled, "fresh onset after cancellation");
    feed(440, 0, Event::Complete);

    d.reset();
    speak();
    feed(4660, .1f, Event::Cancel);
    feed(3000, .1f);
    expect(!d.busy && d.cancelled, "do not re-trigger on the same long sound");
    feed(440, 0);
    speak();
    feed(440, 0, Event::Complete);

    d.reset();
    feed(1000, .00005f);
    feed(40, .0005f, Event::Onset);
    feed(300, .0005f);
    feed(440, .00005f, Event::Complete);
    hyp::vru::SpeechPreview preview;
    std::vector<float> audio;
    auto blocks = [&](int count, float level) {
        int scheduled = 0;
        for (int i = 0; i < count; ++i) {
            audio.insert(audio.end(), 160, level);
            auto event = d.step(level);
            scheduled += preview.observe(d, event, level, audio.size());
        }
        return scheduled;
    };
    d.reset();
    blocks(12, .1f);
    expect(!blocks(13, 0) && blocks(1, 0) == 1 && preview.pending, "preview starts at 140 ms");
    preview.pending = false;
    blocks(28, 0);
    expect(!preview.can_reuse(d, 1, 1, audio.size(), true, audio), "420 ms is too early");
    blocks(10, .08f);
    expect(!preview.start, "late suffix invalidates provisional result");
    expect(blocks(14, 0) == 1, "new pause schedules a fresh decode");
    blocks(1, .002f);
    expect(d.silence && !preview.start && !preview.pending, "noisy tail needs a full decode");
    blocks(10, .1f);
    expect(blocks(44, 0) == 1, "single preview per pause");
    expect(preview.can_reuse(d, 2, 2, audio.size(), false, audio), "exactly silent tail");
    expect(!preview.can_reuse(d, 2, 1, audio.size(), true, audio), "previous recording");
    expect(!preview.can_reuse(d, 2, 2, audio.size() - 1, true, audio), "wrong length");
    audio.back() = .0005f;
    expect(!preview.can_reuse(d, 2, 2, audio.size(), false, audio), "miss or duplicate with quiet noise");
    expect(preview.can_reuse(d, 2, 2, audio.size(), true, audio), "unique hit with quiet noise");
    std::puts("Speech endpoint tests passed");
}
