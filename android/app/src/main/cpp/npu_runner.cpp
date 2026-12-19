#include "npu_runner.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#ifdef VESPER_HAS_LITERT
// Public LiteRT C++ API (com.google.ai.edge.litert:litert).
// Only NPU execution requires the optional Google Tensor SDK runtime artifact
// (com.google.ai.edge.litert:litert-npu-runtime-google-tensor).
#include "litert/cc/litert_compiled_model.h"
#include "litert/cc/litert_environment.h"
#include "litert/cc/litert_model.h"
#include "litert/cc/litert_options.h"
#include "litert/cc/litert_tensor_buffer.h"
#endif

namespace vesper {

namespace {

using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

std::string jsonEsc(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 4);
    for (char c : in) {
        if (c == '\\' || c == '"') { out.push_back('\\'); out.push_back(c); }
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
    }
    return out;
}

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    size_t idx = static_cast<size_t>(std::clamp(p, 0.0, 1.0) * static_cast<double>(v.size() - 1));
    return v[idx];
}

std::string shapeString(int h, int w, int c) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "[1, %d, %d, %d]", h, w, c);
    return buf;
}

} // namespace

std::string NpuProbeReport::toJson() const {
    char buf[1024];
    std::snprintf(buf, sizeof(buf),
                  "{\"ok\":%s,\"usingStandIn\":%s,\"litertCompiled\":%s,\"probablyCpu\":%s,"
                  "\"modelPath\":\"%s\",\"accelerator\":\"%s\","
                  "\"inputType\":\"%s\",\"outputType\":\"%s\","
                  "\"inputShape\":\"%s\",\"outputShape\":\"%s\","
                  "\"initMs\":%.2f,\"medianMs\":%.2f,\"p95Ms\":%.2f,\"cpuMedianMs\":%.2f,"
                  "\"runs\":%d,\"error\":\"%s\"}",
                  ok ? "true" : "false",
                  usingStandIn ? "true" : "false",
                  litertCompiled ? "true" : "false",
                  probablyCpu ? "true" : "false",
                  jsonEsc(modelPath).c_str(),
                  jsonEsc(accelerator).c_str(),
                  jsonEsc(inputType).c_str(),
                  jsonEsc(outputType).c_str(),
                  jsonEsc(inputShape).c_str(),
                  jsonEsc(outputShape).c_str(),
                  initMs, medianMs, p95Ms, cpuMedianMs,
                  runs,
                  jsonEsc(error).c_str());
    return buf;
}

void NpuRunner::start() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (worker_.joinable()) return;
    stop_ = false;
    worker_ = std::thread([this] { workerLoop(); });
}

void NpuRunner::shutdown() {
    if (probeThread_.joinable()) probeThread_.join();
    {
        std::lock_guard<std::mutex> lk(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    readyCv_.notify_all();
    if (worker_.joinable()) worker_.join();
    modelLoaded_ = false;
}

void NpuRunner::setChipName(const std::string& chip) {
    std::lock_guard<std::mutex> lk(metaMutex_);
    chipName_ = chip.empty() ? "unknown" : chip;
}

std::string NpuRunner::chipName() const {
    std::lock_guard<std::mutex> lk(metaMutex_);
    return chipName_;
}

std::string NpuRunner::accelerator() const {
    std::lock_guard<std::mutex> lk(metaMutex_);
    return accelerator_;
}

bool NpuRunner::loadModel(const std::string& path, int width, int height, int channels, bool cpuOnly) {
    const auto t0 = Clock::now();
    if (path.empty()) {
        std::lock_guard<std::mutex> lk(metaMutex_);
        modelPath_.clear();
        accelerator_ = "stand-in (CPU copy)";
        usingStandIn_ = true;
        modelLoaded_ = true;
        NPU_LOGI("Loaded identity stand-in (%dx%dx%d) in %.2f ms", width, height, channels, msSince(t0));
        return true;
    }

#ifdef VESPER_HAS_LITERT
    // Create LiteRT Environment + Model + CompiledModel.
    // On Tensor G5/G6 with the NPU runtime present, request NPU with GPU fallback;
    // when cpuOnly == true, force CPU for the silent-fallback baseline comparison.
    auto env = litert::Environment::Create({});
    if (!env) {
        NPU_LOGE("LiteRT Environment::Create failed");
        return false;
    }
    auto model = litert::Model::CreateFromFile(path);
    if (!model) {
        NPU_LOGE("LiteRT Model::CreateFromFile failed for '%s'", path.c_str());
        return false;
    }
    auto opts = litert::Options::Create();
    if (!opts) {
        NPU_LOGE("LiteRT Options::Create failed");
        return false;
    }
    if (cpuOnly) {
        opts->SetHardwareAccelerators(litert::HwAccelerators::kCpu);
    } else {
        opts->SetHardwareAccelerators(litert::HwAccelerators::kNpu | litert::HwAccelerators::kGpu);
    }
    auto compiled = litert::CompiledModel::Create(*env, *model, *opts);
    if (!compiled) {
        NPU_LOGW("LiteRT CompiledModel::Create (NPU|GPU) failed, retrying CPU for '%s'", path.c_str());
        opts->SetHardwareAccelerators(litert::HwAccelerators::kCpu);
        compiled = litert::CompiledModel::Create(*env, *model, *opts);
        if (!compiled) {
            NPU_LOGE("LiteRT CompiledModel::Create failed for '%s'", path.c_str());
            return false;
        }
        std::lock_guard<std::mutex> lk(metaMutex_);
        modelPath_ = path;
        accelerator_ = "CPU (fallback)";
        usingStandIn_ = false;
        modelLoaded_ = true;
    } else {
        std::lock_guard<std::mutex> lk(metaMutex_);
        modelPath_ = path;
        accelerator_ = cpuOnly ? "CPU" : "NPU/GPU (requested)";
        usingStandIn_ = false;
        modelLoaded_ = true;
    }
    NPU_LOGI("Loaded LiteRT model '%s' in %.2f ms (accel=%s)", path.c_str(), msSince(t0), accelerator().c_str());
    return true;
#else
    (void)cpuOnly;
    NPU_LOGW("Built without LiteRT (VESPER_HAS_LITERT unset); falling back to identity stand-in for '%s'", path.c_str());
    {
        std::lock_guard<std::mutex> lk(metaMutex_);
        modelPath_ = path;
        accelerator_ = "stand-in (CPU copy)";
        usingStandIn_ = true;
        modelLoaded_ = true;
    }
    return true;
#endif
}

bool NpuRunner::submit(uint64_t frameId,
                       int inIdx,
                       int outIdx,
                       const NpuBufferView& input,
                       const NpuBufferView& output,
                       int width,
                       int height,
                       int channels) {
    start();
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (stop_) return false;
        pendingQueue_.push_back(Job{frameId, inIdx, outIdx, input, output, width, height, channels});
    }
    cv_.notify_one();
    return true;
}

void NpuRunner::setOnCompleteCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(mutex_);
    onComplete_ = std::move(cb);
}

bool NpuRunner::hasResult(uint64_t frameId) const {
    std::lock_guard<std::mutex> lk(mutex_);
    for (const auto& r : readyQueue_) {
        if (r.frameId == frameId) return true;
    }
    return false;
}

bool NpuRunner::tryTakeResult(uint64_t frameId,
                              NpuResult* out,
                              std::vector<NpuResult>* staleOut) {
    std::lock_guard<std::mutex> lk(mutex_);
    bool found = false;
    for (auto it = readyQueue_.begin(); it != readyQueue_.end(); ) {
        if (it->frameId == frameId && !found) {
            if (out) *out = *it;
            it = readyQueue_.erase(it);
            found = true;
        } else if (it->frameId < frameId) {
            if (staleOut) staleOut->push_back(*it);
            it = readyQueue_.erase(it);
        } else {
            ++it;
        }
    }
    return found;
}

bool NpuRunner::pollResult(NpuResult* out) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (readyQueue_.empty()) return false;
    if (out) *out = readyQueue_.front();
    readyQueue_.pop_front();
    return true;
}

bool NpuRunner::waitForResult(uint64_t frameId,
                              std::chrono::steady_clock::time_point deadline,
                              NpuResult* out,
                              std::vector<NpuResult>* staleOut) {
    std::unique_lock<std::mutex> lk(mutex_);
    for (;;) {
        // Drain any older results whose frameId != requested frameId into staleOut.
        for (auto it = readyQueue_.begin(); it != readyQueue_.end(); ) {
            if (it->frameId == frameId) {
                if (out) *out = *it;
                readyQueue_.erase(it);
                return true;
            }
            if (staleOut) staleOut->push_back(*it);
            it = readyQueue_.erase(it);
        }
        if (stop_) return false;
        if (readyCv_.wait_until(lk, deadline) == std::cv_status::timeout) {
            // Final check after timeout in case completion raced the deadline.
            for (auto it = readyQueue_.begin(); it != readyQueue_.end(); ) {
                if (it->frameId == frameId) {
                    if (out) *out = *it;
                    readyQueue_.erase(it);
                    return true;
                }
                if (staleOut) staleOut->push_back(*it);
                it = readyQueue_.erase(it);
            }
            return false;
        }
    }
}

bool NpuRunner::runInference(const Job& job, double& elapsedMs) {
    const auto t0 = Clock::now();
    if (!job.input.hostPtr || !job.output.hostPtr) {
        elapsedMs = msSince(t0);
        return false;
    }
    const size_t copyBytes = std::min(job.input.bytes, job.output.bytes);
    if (copyBytes == 0) {
        elapsedMs = msSince(t0);
        return false;
    }

#ifdef VESPER_HAS_LITERT
    // When LiteRT CompiledModel is active, wrap job.input.ahb / job.output.ahb
    // via TensorBuffer::CreateFromAhwb for zero-copy execution.
#endif
    // Identity stand-in: copy input -> output unchanged so pack -> unpack
    // reproduces the quad image within fp16 rounding.
    std::memcpy(job.output.hostPtr, job.input.hostPtr, copyBytes);
    const int dMs = delayMs_.load();
    const int dEvery = std::max(1, delayEvery_.load());
    if (dMs > 0 && job.frameId > 0 && (job.frameId % static_cast<uint64_t>(dEvery)) == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(dMs));
    }
    elapsedMs = msSince(t0);
    return true;
}

void NpuRunner::workerLoop() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            cv_.wait(lk, [this] { return stop_ || !pendingQueue_.empty(); });
            if (stop_ && pendingQueue_.empty()) return;
            job = pendingQueue_.front();
            pendingQueue_.pop_front();
        }
        double elapsed = 0.0;
        const bool ok = runInference(job, elapsed);
        if (ok) {
            lastLatencyMs_ = elapsed;
            ++completedFrames_;
            std::function<void()> cb;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                NpuResult res{job.frameId, job.inIdx, job.outIdx, elapsed, Clock::now()};
                const int delay = delayFrames_.load();
                if (delay <= 0) {
                    readyQueue_.push_back(res);
                } else {
                    // Hold results back by `delay` completed frames to simulate a slow NPU.
                    delayedQueue_.push_back(res);
                    while (static_cast<int>(delayedQueue_.size()) > delay) {
                        readyQueue_.push_back(delayedQueue_.front());
                        delayedQueue_.pop_front();
                    }
                }
                cb = onComplete_;
                readyCv_.notify_all();
            }
            if (cb) cb();
        }
    }
}

void NpuRunner::startProbe(const std::string& modelPath,
                           std::vector<uint16_t> fp16Input,
                           int width,
                           int height,
                           int channels,
                           int runs) {
    if (probeRunning_.exchange(true)) return;
    if (probeThread_.joinable()) probeThread_.join();
    probeThread_ = std::thread([this, modelPath, data = std::move(fp16Input), width, height, channels, runs] {
        NpuProbeReport rep = executeProbe(modelPath, data, width, height, channels, runs);
        {
            std::lock_guard<std::mutex> lk(metaMutex_);
            lastProbe_ = rep;
        }
        probeRunning_ = false;
    });
}

NpuProbeReport NpuRunner::probeReport() const {
    std::lock_guard<std::mutex> lk(metaMutex_);
    return lastProbe_;
}

NpuProbeReport NpuRunner::executeProbe(const std::string& modelPath,
                                       const std::vector<uint16_t>& fp16Input,
                                       int width,
                                       int height,
                                       int channels,
                                       int runs) {
    NpuProbeReport r;
    r.modelPath = modelPath;
    r.litertCompiled = litertCompiled();
    r.runs = std::max(1, runs);
    r.inputShape = shapeString(height, width, channels);
    r.outputShape = shapeString(height, width, channels);
    r.inputType = "fp16";
    r.outputType = "fp16";

    const size_t elems = static_cast<size_t>(width) * height * channels;
    if (width <= 0 || height <= 0 || channels <= 0 || fp16Input.size() < elems) {
        r.ok = false;
        r.error = "invalid probe input dimensions";
        NPU_LOGE("Probe failed: %s", r.error.c_str());
        return r;
    }

    const auto initT0 = Clock::now();
    const bool loaded = loadModel(modelPath, width, height, channels, /*cpuOnly=*/false);
    r.initMs = msSince(initT0);
    if (!loaded) {
        r.ok = false;
        r.error = "failed to load model";
        return r;
    }
    r.usingStandIn = usingStandIn_.load();
    r.accelerator = accelerator();

    std::vector<uint16_t> out(elems);
    const size_t bytes = elems * sizeof(uint16_t);
    NpuBufferView inView{nullptr, const_cast<uint16_t*>(fp16Input.data()), bytes};
    NpuBufferView outView{nullptr, out.data(), bytes};

    // Warm-up run.
    double tmpMs = 0.0;
    runInference(Job{0, -1, -1, inView, outView, width, height, channels}, tmpMs);

    std::vector<double> times;
    times.reserve(static_cast<size_t>(r.runs));
    for (int i = 0; i < r.runs; ++i) {
        double ms = 0.0;
        runInference(Job{static_cast<uint64_t>(i + 1), -1, -1, inView, outView, width, height, channels}, ms);
        times.push_back(ms);
    }
    r.medianMs = percentile(times, 0.50);
    r.p95Ms = percentile(times, 0.95);

    // Baseline CPU timing to catch silent CPU fallback (LiteRT issue #11251).
    const int cpuRuns = std::min(10, r.runs);
    std::vector<double> cpuTimes;
    cpuTimes.reserve(static_cast<size_t>(cpuRuns));
    for (int i = 0; i < cpuRuns; ++i) {
        const auto ct0 = Clock::now();
        std::memcpy(out.data(), fp16Input.data(), bytes);
        cpuTimes.push_back(msSince(ct0));
    }
    r.cpuMedianMs = percentile(cpuTimes, 0.50);
    if (r.usingStandIn) {
        r.probablyCpu = true;
    } else if (r.cpuMedianMs > 0.0 && r.medianMs >= r.cpuMedianMs * 0.8) {
        r.probablyCpu = true;
    }
    r.ok = true;

    NPU_LOGI("NPU Probe: chip=%s, model=%s, accel=%s, init=%.2f ms, median=%.2f ms, p95=%.2f ms, cpu=%.2f ms, probablyCpu=%s, io=%s/%s %s, runs=%d",
             chipName().c_str(),
             r.modelPath.empty() ? "<stand-in>" : r.modelPath.c_str(),
             r.accelerator.c_str(),
             r.initMs, r.medianMs, r.p95Ms, r.cpuMedianMs,
             r.probablyCpu ? "YES" : "no",
             r.inputType.c_str(), r.outputType.c_str(), r.inputShape.c_str(), r.runs);
    return r;
}

std::string NpuRunner::infoJson(bool zeroCopyActive) const {
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "{\"chip\":\"%s\",\"litertCompiled\":%s,\"modelLoaded\":%s,\"usingStandIn\":%s,"
                  "\"accelerator\":\"%s\",\"zeroCopy\":%s,\"lastLatencyMs\":%.2f,"
                  "\"completedFrames\":%llu,\"lateFrames\":%llu,\"probeRunning\":%s}",
                  jsonEsc(chipName()).c_str(),
                  litertCompiled() ? "true" : "false",
                  modelLoaded_.load() ? "true" : "false",
                  usingStandIn_.load() ? "true" : "false",
                  jsonEsc(accelerator()).c_str(),
                  zeroCopyActive ? "true" : "false",
                  lastLatencyMs_.load(),
                  static_cast<unsigned long long>(completedFrames_.load()),
                  static_cast<unsigned long long>(lateFrames_.load()),
                  probeRunning_.load() ? "true" : "false");
    return buf;
}

} // namespace vesper
