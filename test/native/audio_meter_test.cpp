// Host test of the pure audio level meter (audio_meter.cpp, built with VESPER_NO_AAUDIO).
#include "audio_meter.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

using vesper::AudioMeter;

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { std::printf("FAIL: " __VA_ARGS__); std::printf("\n"); ++failures; } } while (0)

int main() {
    // Silence before anything was fed.
    {
        AudioMeter m;
        auto l = m.read();
        CHECK(!l.active && !l.clipped && l.peakDb[0] <= -119.0f, "fresh meter is silent and inactive");
    }
    // Stereo: left at half scale (-6 dB), right at a tenth (-20 dB); peak held over two blocks.
    {
        AudioMeter m;
        std::vector<int16_t> a = {16384, 3277, -100, 100};
        std::vector<int16_t> b = {-8000, -3000, 0, 0};
        m.add(a.data(), 2, 2);
        m.add(b.data(), 2, 2);
        auto l = m.read();
        CHECK(l.active, "fed meter is active");
        CHECK(std::fabs(l.peakDb[0] - (-6.02f)) < 0.05f, "left peak -6 dB, got %.2f", l.peakDb[0]);
        CHECK(std::fabs(l.peakDb[1] - (-20.0f)) < 0.05f, "right peak -20 dB, got %.2f", l.peakDb[1]);
        CHECK(!l.clipped, "no clip at -6 dB");
        auto again = m.read();
        CHECK(!again.active && again.peakDb[0] <= -119.0f, "a read starts over");
    }
    // Negative full scale clips and does not overflow; mono feeds both meters.
    {
        AudioMeter m;
        std::vector<int16_t> mono = {0, -32768, 5};
        m.add(mono.data(), 3, 1);
        auto l = m.read();
        CHECK(l.clipped, "-32768 counts as clipped");
        CHECK(std::fabs(l.peakDb[0]) < 0.01f && std::fabs(l.peakDb[1]) < 0.01f, "mono full scale = 0 dB on both");
    }
    // Just under the clip line (-0.2 dB) is not a clip.
    {
        AudioMeter m;
        std::vector<int16_t> s = {32020, 0};
        m.add(s.data(), 1, 2);
        CHECK(!m.read().clipped, "-0.2 dB is not clipped");
    }
    CHECK(AudioMeter::toDb(0) == -120.0f, "silence is -120 dB");
    if (failures) return 1;
    std::printf("all audio meter tests passed\n");
    return 0;
}
