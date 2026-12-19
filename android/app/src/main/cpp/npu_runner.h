#pragma once

#include "app_log.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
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

struct NpuResult {
    uint64_t frameId = 0;
    int inIdx = -1;
    int outIdx = -1;
    double latencyMs = 0.0;
    std::chrono::steady_clock::time_point completedAt{};
};

// Dedicated worker thread for NPU / LiteRT inference.
// Threading contract:
//   - submit() is non-blocking and only called AFTER the GPU pack fence has signalled.
//   - Each submitted job carries explicit input/output buffer indices and frameId.
//   - pollResult() is non-blocking and returns completed jobs with their exact frameId
//     and buffer indices so the caller can return ownership safely.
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

    // Test hooks: artificially delay NPU worker execution so the submit thread's
    // real deadline logic, fallback path, and mixed-frame isolation can be verified.
    void setArtificialDelayFrames(int frames) { delayFrames_ = frames > 0 ? frames : 0; }
    int artificialDelayFrames() const { return delayFrames_.load(); }
    void setArtificialDelayMs(int ms) { delayMs_ = ms > 0 ? ms : 0; delayEvery_ = 1; }
    void setArtificialDelayPattern(int everyN, int ms) {
        delayEvery_ = everyN > 0 ? everyN : 1;
        delayMs_ = ms > 0 ? ms : 0;
    }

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

    // Non-blocking frame submission. Must only be called after the GPU fence for
    // input buffer `inIdx` has signalled.
    bool submit(uint64_t frameId,
                int inIdx,
                int outIdx,
                const NpuBufferView& input,
                const NpuBufferView& output,
                int width,
                int height,
                int channels);

    // Callback invoked on the NPU worker thread whenever a job completes
    // (used by VulkanEngine's pipelined submit thread to wake without polling).
    void setOnCompleteCallback(std::function<void()> cb);

    // Non-destructive check for whether a result for `frameId` is already queued.
    bool hasResult(uint64_t frameId) const;

    // Non-blocking check for a specific `frameId`.
    // Returns true if `frameId` was found and popped into `out`.
    // Older results (r.frameId < frameId) are popped into `staleOut` so the caller
    // can reclaim their buffers; newer out-of-order results stay queued.
    bool tryTakeResult(uint64_t frameId,
                       NpuResult* out,
                       std::vector<NpuResult>* staleOut = nullptr);

    // Non-blocking poll for any completed inference result.
    bool pollResult(NpuResult* out);

    // Blocks the calling thread (submit thread only, NEVER the camera thread)
    // until a result for `frameId` is ready or `deadline` passes.
    // Returns true if `frameId` completed in time. Any unrelated/stale results
    // that arrive earlier are pushed to `staleOut` so the caller can return their buffers.
    bool waitForResult(uint64_t frameId,
                       std::chrono::steady_clock::time_point deadline,
                       NpuResult* out,
                       std::vector<NpuResult>* staleOut = nullptr);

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
    uint64_t usedFrames() const { return usedFrames_.load(); }
    uint64_t lateFrames() const { return lateFrames_.load(); }
    void recordUsedFrame() { ++usedFrames_; }
    void recordLateFrame() { ++lateFrames_; }
    void resetStats() {
        completedFrames_ = 0;
        usedFrames_ = 0;
        lateFrames_ = 0;
        lastLatencyMs_ = 0.0;
    }

    std::string infoJson(bool zeroCopyActive) const;

private:
    struct Job {
        uint64_t frameId = 0;
        int inIdx = -1;
        int outIdx = -1;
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
    std::atomic<uint64_t> usedFrames_{0};
    std::atomic<uint64_t> lateFrames_{0};
    std::atomic<int> delayFrames_{0};
    std::atomic<int> delayMs_{0};
    std::atomic<int> delayEvery_{1};

    std::thread worker_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable readyCv_;
    std::function<void()> onComplete_;
    bool stop_ = false;
    std::deque<Job> pendingQueue_;
    std::deque<NpuResult> delayedQueue_;
    std::deque<NpuResult> readyQueue_;

    std::atomic<bool> probeRunning_{false};
    std::thread probeThread_;

#ifdef VESPER_HAS_LITERT
    void* litertEnv_ = nullptr;
    void* litertModel_ = nullptr;
    void* litertCompiled_ = nullptr;
#endif
};

} // namespace vesper
