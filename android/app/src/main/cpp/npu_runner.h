#pragma once

#include "app_log.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct AHardwareBuffer;

#define NPU_TAG "Vesper_NPU"
#define NPU_LOGI(...) vesperLog(ANDROID_LOG_INFO, NPU_TAG, __VA_ARGS__)
#define NPU_LOGW(...) vesperLog(ANDROID_LOG_WARN, NPU_TAG, __VA_ARGS__)
#define NPU_LOGE(...) vesperLog(ANDROID_LOG_ERROR, NPU_TAG, __VA_ARGS__)

namespace vesper {

// Metadata about the loaded model / probe run.
struct NpuProbeReport {
    bool ok = false;
    bool usingStandIn = true;       // true when LiteRT isn't compiled in or no model file loaded
    bool litertCompiled = false;    // built with -DVESPER_HAS_LITERT
    bool probablyCpu = false;       // true if latency matches CPU-only baseline (issue #11251 guard)
    std::string modelPath;
    std::string accelerator = "stand-in (CPU copy)";
    std::string inputType = "fp16";
    std::string outputType = "fp16";
    std::string inputShape;
    std::string outputShape;
    double initMs = 0.0;
    double medianMs = 0.0;
    double p95Ms = 0.0;
    double cpuMedianMs = 0.0;
    int runs = 0;
    std::string error;

    std::string toJson() const;
};

// Shared buffer pair passed between VulkanEngine and NpuRunner.
// Either zero-copy AHardwareBuffer (BLOB) or host-visible CPU pointers.
struct NpuBufferView {
    AHardwareBuffer* ahb = nullptr; // non-null when using zero-copy AHB path
    void* hostPtr = nullptr;        // non-null when using staging copy (or locked AHB)
    size_t bytes = 0;
};

// Dedicated worker thread for NPU / LiteRT inference.
// Threading contract:
//   - submit() is non-blocking and never stalls the camera or submit thread.
//   - If the worker is still busy with a previous frame, the old pending job is
//     replaced so extra latency stays bounded to at most 1 frame.
//   - pollResult() is non-blocking and returns the most recently completed frame.
//   - When compiled without -DVESPER_HAS_LITERT, uses an identity copy stand-in
//     so the full async GPU<->NPU data path can be verified without Tensor SDK.
class NpuRunner {
public:
    NpuRunner() = default;
    ~NpuRunner() { shutdown(); }

    NpuRunner(const NpuRunner&) = delete;
    NpuRunner& operator=(const NpuRunner&) = delete;

    // Starts the worker thread (idempotent).
    void start();
    void shutdown();

    // Informational chip string set from Kotlin (Build.SOC_MODEL / HARDWARE).
    void setChipName(const std::string& chip);
    std::string chipName() const;

    // Whether LiteRT headers & runtime were compiled into this binary.
    static constexpr bool litertCompiled() {
#ifdef VESPER_HAS_LITERT
        return true;
#else
        return false;
#endif
    }

    // Loads a model (.tflite) for the given shape. Empty path uses identity stand-in.
    bool loadModel(const std::string& path, int width, int height, int channels, bool cpuOnly = false);
    bool modelLoaded() const { return modelLoaded_.load(); }
    bool usingStandIn() const { return usingStandIn_.load(); }
    std::string accelerator() const;

    // Non-blocking frame submission. Returns false if the worker wasn't ready
    // (the caller falls back to the normal GPU clean path for this frame).
    bool submit(uint64_t frameId,
                const NpuBufferView& input,
                const NpuBufferView& output,
                int width,
                int height,
                int channels);

    // Non-blocking poll for a completed inference result.
    // Returns true if a new completed result was written to the out params.
    bool pollResult(uint64_t* frameId, double* latencyMs);

    // Asynchronous probe (runs on a separate thread; never blocks UI or camera).
    void startProbe(const std::string& modelPath,
                    std::vector<uint16_t> fp16Input,
                    int width,
                    int height,
                    int channels,
                    int runs);
    bool probeRunning() const { return probeRunning_.load(); }
    NpuProbeReport probeReport() const;

    // Stats for status JSON.
    double lastLatencyMs() const { return lastLatencyMs_.load(); }
    uint64_t completedFrames() const { return completedFrames_.load(); }
    uint64_t lateFrames() const { return lateFrames_.load(); }
    void recordLateFrame() { ++lateFrames_; }
    void resetStats() {
        completedFrames_ = 0;
        lateFrames_ = 0;
        lastLatencyMs_ = 0.0;
    }

    std::string infoJson(bool zeroCopyActive) const;

private:
    struct Job {
        uint64_t frameId = 0;
        NpuBufferView input;
        NpuBufferView output;
        int width = 0;
        int height = 0;
        int channels = 0;
    };

    void workerLoop();
    bool runInference(const Job& job, double& elapsedMs);
    NpuProbeReport executeProbe(const std::string& modelPath,
                                const std::vector<uint16_t>& fp16Input,
                                int width,
                                int height,
                                int channels,
                                int runs);

    mutable std::mutex metaMutex_;
    std::string chipName_ = "unknown";
    std::string accelerator_ = "stand-in (CPU copy)";
    std::string modelPath_;
    NpuProbeReport lastProbe_;

    std::atomic<bool> modelLoaded_{false};
    std::atomic<bool> usingStandIn_{true};
    std::atomic<double> lastLatencyMs_{0.0};
    std::atomic<uint64_t> completedFrames_{0};
    std::atomic<uint64_t> lateFrames_{0};

    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;
    bool hasPending_ = false;
    Job pending_{};
    bool hasResult_ = false;
    uint64_t resultFrameId_ = 0;
    double resultLatencyMs_ = 0.0;

    std::atomic<bool> probeRunning_{false};
    std::thread probeThread_;

#ifdef VESPER_HAS_LITERT
    // Opaque LiteRT CompiledModel handles when compiled with the Tensor SDK.
    // CompiledModel is created with Options(Accelerator.NPU, Accelerator.GPU).
    void* litertEnv_ = nullptr;
    void* litertModel_ = nullptr;
    void* litertCompiled_ = nullptr;
#endif
};

} // namespace vesper
