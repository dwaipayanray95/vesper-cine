#include "audio_meter.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#ifndef VESPER_NO_AAUDIO
#include "app_log.h"
#include <android/log.h>
#define AM_TAG "Vesper_Audio"
#define AMLOGI(...) vesperLog(ANDROID_LOG_INFO, AM_TAG, __VA_ARGS__)
#define AMLOGW(...) vesperLog(ANDROID_LOG_WARN, AM_TAG, __VA_ARGS__)
#endif

namespace vesper {

namespace {

// Full scale minus 0.1 dB counts as clipped (32768 * 10^(-0.1/20) = 32392).
constexpr int32_t kClipLevel = 32392;

void raiseTo(std::atomic<int32_t>& a, int32_t v) {
    int32_t cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
    }
}

} // namespace

AudioMeter& audioMeter() {
    static AudioMeter meter;
    return meter;
}

float AudioMeter::toDb(int32_t peak) {
    if (peak <= 0) return -120.0f;
    return std::max(-120.0f, 20.0f * std::log10(static_cast<float>(peak) / 32768.0f));
}

void AudioMeter::add(const int16_t* samples, int32_t frames, int32_t channels) {
    if (!samples || frames <= 0 || channels < 1) return;
    int32_t peak[2] = {0, 0};
    for (int32_t i = 0; i < frames; ++i) {
        const int16_t* f = samples + static_cast<size_t>(i) * channels;
        // |-32768| = 32768 fits in int32.
        const int32_t l = std::abs(static_cast<int32_t>(f[0]));
        const int32_t r = channels > 1 ? std::abs(static_cast<int32_t>(f[1])) : l;
        if (l > peak[0]) peak[0] = l;
        if (r > peak[1]) peak[1] = r;
    }
    raiseTo(peak_[0], peak[0]);
    raiseTo(peak_[1], peak[1]);
    if (peak[0] >= kClipLevel || peak[1] >= kClipLevel) clipped_.store(true, std::memory_order_relaxed);
    fed_.store(true, std::memory_order_relaxed);
}

AudioLevels AudioMeter::read() {
    AudioLevels out;
    out.peakDb[0] = toDb(peak_[0].exchange(0, std::memory_order_relaxed));
    out.peakDb[1] = toDb(peak_[1].exchange(0, std::memory_order_relaxed));
    out.clipped = clipped_.exchange(false, std::memory_order_relaxed);
    out.active = fed_.exchange(false, std::memory_order_relaxed);
    return out;
}

#ifndef VESPER_NO_AAUDIO

namespace {

aaudio_data_callback_result_t monitorCallback(AAudioStream* s, void*, void* data, int32_t frames) {
    audioMeter().add(static_cast<const int16_t*>(data), frames, AAudioStream_getChannelCount(s));
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

} // namespace

bool AudioMonitor::start(int32_t deviceId) {
    if (stream_ && device_ == deviceId) return true;
    stop();
    AAudioStreamBuilder* b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return false;
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT);
    AAudioStreamBuilder_setSampleRate(b, 48000);
    AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    // Same preset as the recorder, so the meter shows the level the clip gets.
    AAudioStreamBuilder_setInputPreset(b, AAUDIO_INPUT_PRESET_CAMCORDER);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    if (deviceId > 0) AAudioStreamBuilder_setDeviceId(b, deviceId);
    AAudioStreamBuilder_setDataCallback(b, &monitorCallback, nullptr);
    AAudioStream* s = nullptr;
    const aaudio_result_t r = AAudioStreamBuilder_openStream(b, &s);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK || !s) {
        AMLOGW("Level monitor: microphone unavailable (%d)", r);
        return false;
    }
    if (AAudioStream_requestStart(s) != AAUDIO_OK) {
        AAudioStream_close(s);
        AMLOGW("Level monitor: microphone did not start");
        return false;
    }
    stream_ = s;
    device_ = deviceId;
    AMLOGI("Level monitor on (requested device %d, opened device %d, %d ch)", deviceId, AAudioStream_getDeviceId(s),
           AAudioStream_getChannelCount(s));
    return true;
}

void AudioMonitor::stop() {
    if (!stream_) return;
    AAudioStream_requestStop(stream_);
    AAudioStream_close(stream_);
    stream_ = nullptr;
    AMLOGI("Level monitor off");
}

#endif

} // namespace vesper
