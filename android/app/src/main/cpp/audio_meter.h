#pragma once
// Audio level meters (0.30.0).
//
// AudioMeter is pure and lock-free: the AAudio callback (recorder or the
// preview monitor) adds blocks of interleaved int16 samples, the UI polls the
// highest peak per channel since its last read (~15 times a second). Host
// tested in test/native/audio_meter_test.cpp.
//
// AudioMonitor (Android only) is a small AAudio input stream that feeds the
// meter while the camera is streaming but NOT recording, so levels can be set
// before a take. It is never open at the same time as the recorder's stream.

#include <atomic>
#include <cstdint>

#ifndef VESPER_NO_AAUDIO // host unit test of the pure meter
#include <aaudio/AAudio.h>
#endif

namespace vesper {

struct AudioLevels {
    float peakDb[2] = {-120.0f, -120.0f}; // dBFS of the highest sample since the last read
    bool clipped = false;                  // a sample at (or within 0.1 dB of) full scale
    bool active = false;                   // a stream has fed the meter since the last read
};

class AudioMeter {
public:
    // Interleaved int16, `channels` 1 or 2 (mono feeds both meters).
    void add(const int16_t* samples, int32_t frames, int32_t channels);
    // Peaks since the previous read, then starts over.
    AudioLevels read();

    static float toDb(int32_t peak); // 0..32768 -> dBFS (-120 for silence)

private:
    std::atomic<int32_t> peak_[2]{0, 0};
    std::atomic<bool> clipped_{false};
    std::atomic<bool> fed_{false};
};

// The one meter shared by the recorder and the monitor.
AudioMeter& audioMeter();

#ifndef VESPER_NO_AAUDIO
class AudioMonitor {
public:
    ~AudioMonitor() { stop(); }
    // deviceId 0 = the system's choice. True when the stream is running.
    bool start(int32_t deviceId);
    void stop();
    bool running() const { return stream_ != nullptr; }
    int32_t deviceId() const { return device_; }

private:
    AAudioStream* stream_ = nullptr;
    int32_t device_ = 0;
};
#endif

} // namespace vesper
