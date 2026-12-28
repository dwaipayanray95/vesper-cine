// End-to-end GPU test: runs the real VulkanEngine + SPIR-V shaders on a host
// Vulkan driver (Mesa lavapipe works) over a synthetic RAW10 frame, and checks
// the P010 the encoder would receive. Build & run: test/native/run_tests.sh
#include "vulkan_engine.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <vector>
#include <thread>
#include <atomic>

// --- Host stand-ins for the Android-only symbols the engine links against ---
extern "C" {
int __android_log_print(int, const char* tag, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::printf("[%s] ", tag);
    std::vprintf(fmt, ap);
    std::printf("\n");
    va_end(ap);
    return 0;
}
void ANativeWindow_acquire(ANativeWindow*) {}
void ANativeWindow_release(ANativeWindow*) {}
int32_t ANativeWindow_setBuffersGeometry(ANativeWindow*, int32_t, int32_t, int32_t) { return 0; }
int32_t ANativeWindow_lock(ANativeWindow*, ANativeWindow_Buffer*, ARect*) { return -1; }
int32_t ANativeWindow_unlockAndPost(ANativeWindow*) { return 0; }
VKAPI_ATTR VkResult VKAPI_CALL vkCreateAndroidSurfaceKHR(VkInstance, const VkAndroidSurfaceCreateInfoKHR*,
                                                         const VkAllocationCallbacks*, VkSurfaceKHR*) {
    return VK_ERROR_EXTENSION_NOT_PRESENT;
}
}

using namespace vesper;
using Vec3 = std::array<float, 3>;

static int failures = 0;
static void check(bool ok, const char* what, double got, double want) {
    if (!ok) { std::printf("FAIL %s: got %.3f want %.3f\n", what, got, want); ++failures; }
}

// Apple Log reference, same constants as render.comp.
static double appleLog(double x) {
    if (x >= 0.01) return 0.08550479 * std::log2(x + 0.00964052) + 0.69336945;
    if (x >= -0.05641088) return 47.28711236 * (x + 0.05641088) * (x + 0.05641088);
    return 0;
}

constexpr int W = 1280, H = 960, STRIDE = W * 5 / 4 + 16, OUT_W = 640, OUT_H = 480;
constexpr float BLACK = 64, WHITE = 1023;

struct Scene {
    // Linear (0..1 of clip) per logical channel for raw pixel (x, y).
    virtual Vec3 at(int x, int y) const = 0;
    virtual ~Scene() = default;
};

// GRBG sensor: even rows G R G R, odd rows B G B G.
static std::vector<uint8_t> makeRaw10(const Scene& scene) {
    std::vector<uint8_t> raw(static_cast<size_t>(STRIDE) * H, 0);
    for (int y = 0; y < H; ++y) {
        for (int g = 0; g < W / 4; ++g) {
            uint8_t lsb = 0;
            for (int i = 0; i < 4; ++i) {
                int x = g * 4 + i;
                Vec3 c = scene.at(x, y);
                bool evenRow = (y & 1) == 0, evenCol = (x & 1) == 0;
                float v = evenRow ? (evenCol ? c[1] : c[0]) : (evenCol ? c[2] : c[1]);
                int dn = static_cast<int>(std::lround(std::clamp(BLACK + v * (WHITE - BLACK), 0.0f, WHITE)));
                raw[y * STRIDE + g * 5 + i] = static_cast<uint8_t>(dn >> 2);
                lsb |= static_cast<uint8_t>((dn & 3) << (2 * i));
            }
            raw[y * STRIDE + g * 5 + 4] = lsb;
        }
    }
    return raw;
}

static FrameParams baseParams(int rotation) {
    FrameParams p{};
    for (float& b : p.blackLevel) b = BLACK;
    p.wbGains[0] = 2.0f; p.wbGains[1] = 1.0f; p.wbGains[2] = 1.25f; p.wbGains[3] = WHITE;
    p.rawInfo[0] = W; p.rawInfo[1] = H; p.rawInfo[2] = STRIDE; p.rawInfo[3] = 1; // GRBG
    p.quadInfo[0] = W / 2; p.quadInfo[1] = H / 2;
    p.cropRect[0] = 0; p.cropRect[1] = 0; p.cropRect[2] = W; p.cropRect[3] = H;
    p.outInfo[0] = OUT_W; p.outInfo[1] = OUT_H; p.outInfo[2] = rotation; p.outInfo[3] = 1;
    p.cfaOffsets[0] = 1.5f; p.cfaOffsets[1] = 0.5f; // R at (1,0)
    p.cfaOffsets[2] = 0.5f; p.cfaOffsets[3] = 1.5f; // B at (0,1)
    const float k = 8.0f;
    p.exposure[0] = k; p.exposure[1] = 0.95f; p.exposure[2] = 0.06f; p.exposure[3] = std::log2(k / 0.18f);
    // Identity camera->Rec.2020 (x k) so expected values are easy to derive.
    p.camToRec2020[0] = k; p.camToRec2020[5] = k; p.camToRec2020[10] = k;
    p.sensorMap[0] = 1; p.sensorMap[1] = 1;
    p.arrayInfo[0] = W; p.arrayInfo[1] = H;
    p.noise[2] = 0.0f; p.noise[3] = 3.3e-5f; // matches makeNoisyRaw10 (uniform +-1% of clip)
    return p;
}

struct P010 {
    const uint16_t* y;
    const uint16_t* uv;
    int luma(int x, int yy) const { return y[yy * OUT_W + x] >> 6; }
    int cb(int x, int yy) const { return uv[(yy / 2) * OUT_W + (x / 2) * 2] >> 6; }
    int cr(int x, int yy) const { return uv[(yy / 2) * OUT_W + (x / 2) * 2 + 1] >> 6; }
};

// Deterministic per-pixel noise so temporal NR has something to average.
static std::vector<uint8_t> makeNoisyRaw10(const Scene& scene, unsigned seed) {
    struct Noisy : Scene {
        const Scene& base; unsigned seed;
        Noisy(const Scene& b, unsigned s) : base(b), seed(s) {}
        Vec3 at(int x, int y) const override {
            Vec3 v = base.at(x, y);
            unsigned h = (x * 73856093u) ^ (y * 19349663u) ^ (seed * 83492791u);
            h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
            float n = ((h & 0xffff) / 65535.0f - 0.5f) * 0.02f; // +-1% of clip
            return {v[0] + n, v[1] + n, v[2] + n};
        }
    };
    return makeRaw10(Noisy(scene, seed));
}

static double regionStdDevY(const struct P010& f, int x0, int y0, int w, int h);

static int yCode(double logv) { return static_cast<int>(std::lround(64 + 876 * logv)); }

// Neutral grey at 18% (after WB and k): raw = 0.18/k / gain per channel.
// Top-left 1/4 block: a saturated highlight (all channels at raw clip).
// Top-right block: pure red subject.
struct TestScene : Scene {
    Vec3 at(int x, int y) const override {
        const float grey = 0.18f / 8.0f;
        if (x < W / 4 && y < H / 4) return {1.0f, 1.0f, 1.0f};
        if (x >= 3 * W / 4 && y < H / 4) return {grey * 4 / 2.0f, grey * 0.25f, grey * 0.25f / 1.25f};
        return {grey / 2.0f, grey, grey / 1.25f};
    }
};

static bool runFrame(VulkanEngine& gpu, const std::vector<uint8_t>& raw, const FrameParams& p,
                     const std::vector<float>* shading, P010& out, const std::vector<int32_t>* defects = nullptr) {
    FrameInput in;
    in.raw = raw.data();
    in.rawSize = raw.size();
    in.params = p;
    if (shading) { in.shading = shading->data(); in.shadingFloats = shading->size(); }
    if (defects) { in.defects = defects->data(); in.defectCount = defects->size() / 2; }
    int slot = -1;
    if (!gpu.processFrame(in, &slot) || slot < 0) { std::puts("runFrame: processFrame failed"); return false; }
    size_t size = 0;
    // The engine's own wait gives up after 1 s (right for a phone). A shared CI
    // runner running a software GPU can need longer for the first frames
    // (shader compilation): keep waiting, the fence is still valid.
    const uint8_t* data = nullptr;
    for (int attempt = 0; attempt < 60 && !data; ++attempt) data = gpu.waitEncoderFrame(slot, &size);
    if (!data) { std::puts("runFrame: frame not finished after 60 s"); return false; }
    static std::vector<uint8_t> copy;
    copy.assign(data, data + size);
    gpu.releaseEncoderFrame(slot);
    out.y = reinterpret_cast<const uint16_t*>(copy.data());
    out.uv = out.y + OUT_W * OUT_H;
    return true;
}

// AI noise reduction (0.34.0): one camera frame through processFrame. The frame
// rendered is the one from kAiDelay calls earlier; `out` gets its P010 if any.
static bool aiStep(VulkanEngine& gpu, const std::vector<uint8_t>& raw, const FrameParams& p, int64_t ts, bool encode,
                   std::vector<uint16_t>* out, int64_t* renderedTs, float noiseS, float noiseO) {
    FrameInput in;
    in.raw = raw.data();
    in.rawSize = raw.size();
    in.params = p;
    in.timestampNs = ts;
    in.aiNoiseS = noiseS;
    in.aiNoiseO = noiseO;
    int slot = -1;
    if (out) out->clear();
    if (!gpu.processFrame(in, encode ? &slot : nullptr, renderedTs)) { std::puts("aiStep: processFrame failed"); return false; }
    gpu.waitGpuIdle(); // lavapipe on a CI runner: keep the next call from dropping (250 ms limit)
    if (slot < 0) return true;
    size_t size = 0;
    const uint8_t* data = nullptr;
    for (int attempt = 0; attempt < 60 && !data; ++attempt) data = gpu.waitEncoderFrame(slot, &size);
    if (!data) { std::puts("aiStep: frame not finished after 60 s"); return false; }
    if (out) {
        const uint16_t* w = reinterpret_cast<const uint16_t*>(data);
        out->assign(w, w + size / 2);
    }
    gpu.releaseEncoderFrame(slot);
    return true;
}

static double regionStdDevY(const P010& f, int x0, int y0, int w, int h) {
    double sum = 0, sq = 0;
    for (int y = y0; y < y0 + h; ++y)
        for (int x = x0; x < x0 + w; ++x) { double v = f.luma(x, y); sum += v; sq += v * v; }
    double n = static_cast<double>(w) * h, mean = sum / n;
    return std::sqrt(std::max(0.0, sq / n - mean * mean));
}

int main() {
    VulkanEngine gpu;
    if (!gpu.initialize()) { std::puts("SKIP: no Vulkan device"); return 0; }
    // The software GPU is far slower than a phone: disable the budget guard so
    // it never throttles NR/alignment mid-test (that made the pan test flaky).
    gpu.setFrameBudgetMs(1e9);
    // Device check (0.27.0): the GPU facts the app reports are consistent with what the engine uses.
    {
        const std::string hq = gpu.hqFormatName();
        check(hq == "R16F" || hq == "RGBA16F" || hq == "none", "device check: HQ format name is one of R16F / RGBA16F / none", 0, 0);
        check((hq != "none") == gpu.oversamplingSupported(), "device check: HQ format agrees with oversamplingSupported()", 0, 0);
        check(!gpu.deviceName().empty(), "device check: GPU name is reported", 0, 0);
        std::printf("Device check info: GPU '%s', 16-bit arithmetic %s, HQ format %s\n", gpu.deviceName().c_str(),
                    gpu.float16Arithmetic() ? "yes" : "no", hq.c_str());
    }
    std::vector<uint8_t> raw = makeRaw10(TestScene());
    P010 f{};

    // 1. Neutral grey, highlights, colour, orientation (rotation 0).
    if (!runFrame(gpu, raw, baseParams(0), nullptr, f)) { std::puts("FAIL frame"); return 1; }
    int greyY = f.luma(OUT_W / 2, OUT_H * 3 / 4);
    check(std::abs(greyY - yCode(appleLog(0.18))) <= 2, "18% grey -> Apple Log 0.488 (Y code)", greyY, yCode(appleLog(0.18)));
    check(std::abs(f.cb(OUT_W / 2, OUT_H * 3 / 4) - 512) <= 2, "grey Cb neutral", f.cb(OUT_W / 2, OUT_H * 3 / 4), 512);
    check(std::abs(f.cr(OUT_W / 2, OUT_H * 3 / 4) - 512) <= 2, "grey Cr neutral", f.cr(OUT_W / 2, OUT_H * 3 / 4), 512);
    // Clipped highlight must be neutral (no magenta) and at clip = k -> Apple Log(8).
    int hiY = f.luma(OUT_W / 16, OUT_H / 16);
    check(std::abs(hiY - yCode(appleLog(8.0))) <= 3, "clipped highlight level (top-left)", hiY, yCode(appleLog(8.0)));
    check(std::abs(f.cb(OUT_W / 16, OUT_H / 16) - 512) <= 3, "clipped highlight Cb neutral", f.cb(OUT_W / 16, OUT_H / 16), 512);
    check(std::abs(f.cr(OUT_W / 16, OUT_H / 16) - 512) <= 3, "clipped highlight Cr neutral", f.cr(OUT_W / 16, OUT_H / 16), 512);
    // Red subject sits top-right: Cr well above neutral, Cb below.
    int redCr = f.cr(OUT_W - OUT_W / 16, OUT_H / 16), redCb = f.cb(OUT_W - OUT_W / 16, OUT_H / 16);
    check(redCr > 600, "red subject Cr (top-right)", redCr, 600);
    check(redCb < 512, "red subject Cb (top-right)", redCb, 512);

    // 2. Rotation 90: the raw top-left highlight must land at output top-right
    //    (output (x, y) samples raw (y, outW - 1 - x)).
    if (!runFrame(gpu, raw, baseParams(90), nullptr, f)) { std::puts("FAIL frame"); return 1; }
    int rotY = f.luma(OUT_W - OUT_W / 16, OUT_H / 16);
    check(std::abs(rotY - yCode(appleLog(8.0))) <= 3, "rotation 90: highlight at top-right", rotY, yCode(appleLog(8.0)));

    // 3. Lens shading: a uniform 1.5x gain map lifts grey by exactly 1.5x linear.
    std::vector<float> shading(3 * 3 * 4, 1.5f);
    FrameParams p = baseParams(0);
    p.quadInfo[2] = 3; p.quadInfo[3] = 3;
    if (!runFrame(gpu, raw, p, &shading, f)) { std::puts("FAIL frame"); return 1; }
    int shadedY = f.luma(OUT_W / 2, OUT_H * 3 / 4);
    check(std::abs(shadedY - yCode(appleLog(0.27))) <= 2, "lens shading gain applied", shadedY, yCode(appleLog(0.27)));

    // 4. Hot pixel: one stuck green photosite in the grey area.
    std::vector<uint8_t> hot = raw;
    {
        const int hx = W / 2, hy = H * 3 / 4; // even row, even col = G on GRBG
        int g = hx / 4, i = hx % 4;
        hot[hy * STRIDE + g * 5 + i] = 0xFF;
        hot[hy * STRIDE + g * 5 + 4] |= static_cast<uint8_t>(3 << (2 * i));
        auto peak = [&](const P010& fr) {
            int m = 0;
            for (int dy = -2; dy <= 2; ++dy)
                for (int dx = -2; dx <= 2; ++dx) m = std::max(m, fr.luma(hx * OUT_W / W + dx, hy * OUT_H / H + dy));
            return m;
        };
        FrameParams hp = baseParams(0);
        runFrame(gpu, hot, hp, nullptr, f);
        int unfixed = peak(f);
        hp.cleanFlags[0] = 1;
        runFrame(gpu, hot, hp, nullptr, f);
        int fixedPeak = peak(f);
        check(unfixed > greyY + 40, "hot pixel visible without the fix", unfixed, greyY + 40);
        check(fixedPeak <= greyY + 4, "hot pixel removed by the fix", fixedPeak, greyY + 4);
    }

    // 4c. A moderate hot pixel in a noisy dark area (10 sigma, like most of the
    //     Pixel 10's at high ISO, dark sweep 5 Oct): the noise threshold must
    //     come from the neighbours' level. At the hot value itself (shot-noise
    //     term S * v) the old rule demanded ~12 sigma and kept it.
    {
        struct Dark : Scene {
            Vec3 at(int, int) const override { return {0.005f, 0.005f, 0.005f}; }
        };
        const std::vector<uint8_t> darkRaw = makeNoisyRaw10(Dark(), 7);
        std::vector<uint8_t> hotRaw = darkRaw;
        const int hx = W / 2 + 1, hy = H / 2; // GRBG: odd column, even row = R
        {
            uint8_t* gp = &hotRaw[hy * STRIDE + (hx / 4) * 5];
            int i = hx % 4, dn = ((gp[i] << 2) | ((gp[4] >> (2 * i)) & 3)) + 58; // +0.06 of the range: ~10 sigma
            gp[i] = static_cast<uint8_t>(dn >> 2);
            gp[4] = static_cast<uint8_t>((gp[4] & ~(3 << (2 * i))) | ((dn & 3) << (2 * i)));
        }
        FrameParams dp = baseParams(0);
        dp.noise[2] = 1e-3f; dp.noise[3] = 2.8e-5f; // S, O: 3.3e-5 at the scene level, as the generated noise
        dp.cleanFlags[0] = 1;
        auto spot = [&](const P010& fr) {
            int m = 0;
            for (int dy = -2; dy <= 2; ++dy)
                for (int dx = -2; dx <= 2; ++dx) m = std::max(m, fr.luma(hx * OUT_W / W + dx, hy * OUT_H / H + dy));
            return m;
        };
        runFrame(gpu, darkRaw, dp, nullptr, f);
        int clean = spot(f);
        runFrame(gpu, hotRaw, dp, nullptr, f);
        int fixedSpot = spot(f);
        dp.cleanFlags[0] = 0;
        runFrame(gpu, hotRaw, dp, nullptr, f);
        int unfixedSpot = spot(f);
        check(unfixedSpot > clean + 15, "moderate hot pixel visible without the fix", unfixedSpot, clean + 15);
        check(fixedSpot <= clean + 4, "moderate hot pixel (10 sigma) in noisy shadows repaired", fixedSpot, clean + 4);
        std::printf("  moderate hot pixel in shadows: clean %d, unfixed %d, fixed %d (Y codes)\n", clean, unfixedSpot, fixedSpot);

        // 4d. Static hot-pixel map (sensor profile): a listed pixel is replaced
        //     by its neighbours' median before the GPU sees the frame, with the
        //     per-frame rule off.
        std::vector<int32_t> map = {hx, hy};
        runFrame(gpu, hotRaw, dp, nullptr, f, &map);
        int mapped = spot(f);
        check(std::abs(mapped - clean) <= 2, "static hot-pixel map repairs a listed pixel", mapped, clean);
    }

    // 4b. Fine detail must survive the hot-pixel fix. A small white glint on
    //     green foliage lifts R and B far above their neighbours but G only a
    //     little; a per-channel defect filter clamps R and B and leaves a green
    //     speck (seen on device). Invariant: fix on == fix off at the glint.
    {
        struct Glint : Scene {
            Vec3 at(int x, int y) const override {
                const int gx = W / 2 & ~1, gy = H / 2 & ~1; // one quad-aligned 2x2 raw block
                if (x >= gx && x < gx + 2 && y >= gy && y < gy + 2) return {0.35f / 2.0f, 0.35f, 0.35f / 1.25f};
                return {0.04f / 2.0f, 0.30f, 0.04f / 1.25f};
            }
        };
        std::vector<uint8_t> glintRaw = makeRaw10(Glint());
        const int ox = (W / 2 & ~1) * OUT_W / W, oy = (H / 2 & ~1) * OUT_H / H;
        FrameParams gp = baseParams(0);
        runFrame(gpu, glintRaw, gp, nullptr, f);
        int cbOff = f.cb(ox, oy), crOff = f.cr(ox, oy);
        gp.cleanFlags[0] = 1;
        runFrame(gpu, glintRaw, gp, nullptr, f);
        int delta = std::max(std::abs(f.cb(ox, oy) - cbOff), std::abs(f.cr(ox, oy) - crOff));
        check(delta <= 4, "hot-pixel fix keeps a white glint on foliage (no green speck)", delta, 4);
    }

    // 5. Temporal NR lowers noise on a static scene.
    {
        FrameParams tp = baseParams(0);
        runFrame(gpu, makeNoisyRaw10(TestScene(), 1), tp, nullptr, f);
        double noisy = regionStdDevY(f, OUT_W / 4, OUT_H / 2, 64, 64);
        tp.cleanFlags[1] = 1;
        tp.noise[0] = 0.8f;
        for (unsigned i = 2; i < 14; ++i) runFrame(gpu, makeNoisyRaw10(TestScene(), i), tp, nullptr, f);
        double denoised = regionStdDevY(f, OUT_W / 4, OUT_H / 2, 64, 64);
        check(denoised < noisy * 0.6, "temporal NR reduces noise (std dev)", denoised, noisy * 0.6);
        // Motion: a region that changes (grey -> blown highlight) must not ghost.
        struct Flash : Scene { Vec3 at(int, int) const override { return {1, 1, 1}; } };
        runFrame(gpu, makeRaw10(Flash()), tp, nullptr, f);
        int flashY = f.luma(OUT_W / 2, OUT_H * 3 / 4);
        check(std::abs(flashY - yCode(appleLog(8.0))) <= 4, "temporal NR does not ghost on change", flashY, yCode(appleLog(8.0)));
        // Chroma NR keeps luma level.
        FrameParams cp = baseParams(0);
        cp.noise[1] = 1.0f;
        runFrame(gpu, raw, cp, nullptr, f);
        int cY = f.luma(OUT_W / 2, OUT_H * 3 / 4);
        check(std::abs(cY - greyY) <= 2, "chroma NR leaves luma alone", cY, greyY);
    }

    // 5b. Tile alignment: a textured scene panning 12 raw px per frame. With
    //     alignment, temporal NR keeps denoising (history is warped onto the
    //     current frame); without it every tile is "motion" and NR switches off.
    {
        struct Pan : Scene {
            int shift;
            explicit Pan(int s) : shift(s) {}
            Vec3 at(int x, int y) const override {
                float t = 0.5f + 0.5f * std::sin((x + shift) * 0.09f) * std::cos(y * 0.07f);
                float v = 0.01f + 0.03f * t;
                return {v / 2.0f, v, v / 1.25f};
            }
        };
        auto noisyPan = [&](int frame) {
            struct Noisy : Scene {
                Pan pan; unsigned seed;
                Noisy(int sh, unsigned sd) : pan(sh), seed(sd) {}
                Vec3 at(int x, int y) const override {
                    Vec3 v = pan.at(x, y);
                    unsigned h = (x * 73856093u) ^ (y * 19349663u) ^ (seed * 83492791u);
                    h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
                    float n = ((h & 0xffff) / 65535.0f - 0.5f) * 0.02f;
                    return {v[0] + n, v[1] + n, v[2] + n};
                }
            };
            return makeRaw10(Noisy(frame * 12, 100 + frame));
        };
        const int last = 10;
        FrameParams clean0 = baseParams(0);
        runFrame(gpu, makeRaw10(Pan(last * 12)), clean0, nullptr, f); // noiseless truth of the last frame
        std::vector<int> truth;
        for (int y = OUT_H / 3; y < OUT_H * 2 / 3; ++y)
            for (int x = OUT_W / 3; x < OUT_W * 2 / 3; ++x) truth.push_back(f.luma(x, y));
        auto errorVsTruth = [&](const P010& fr) {
            double e = 0; size_t i = 0;
            for (int y = OUT_H / 3; y < OUT_H * 2 / 3; ++y)
                for (int x = OUT_W / 3; x < OUT_W * 2 / 3; ++x) { double d = fr.luma(x, y) - truth[i++]; e += d * d; }
            return std::sqrt(e / static_cast<double>(truth.size()));
        };
        FrameParams single = baseParams(0);
        runFrame(gpu, noisyPan(last), single, nullptr, f);
        double noNr = errorVsTruth(f);
        // 0: no alignment; 1: motion search every 2nd frame (normal);
        // 2: every 4th frame (the guard's first step when the GPU is tight).
        double errs[3] = {};
        for (int mode = 0; mode < 3; ++mode) {
            FrameParams tp = baseParams(0);
            tp.cleanFlags[1] = 1;
            tp.cleanFlags[3] = mode > 0;
            tp.noise[0] = 0.8f;
            gpu.setAlignInterval(mode == 2 ? 4 : 0);
            for (int fr = 0; fr <= last; ++fr) runFrame(gpu, noisyPan(fr), tp, nullptr, f);
            double err = errs[mode] = errorVsTruth(f);
            if (mode == 1) check(err < noNr * 0.75, "aligned temporal NR denoises a pan (RMS error vs truth)", err, noNr * 0.75);
            else if (mode == 2) check(err < noNr * 0.75, "alignment every 4th frame still denoises a pan", err, noNr * 0.75);
            else check(err < noNr * 1.3, "unaligned temporal NR does not ghost on a pan", err, noNr * 1.3);
        }
        gpu.setAlignInterval(0);
        std::printf("  pan RMS error vs truth: no NR %.2f, TNR unaligned %.2f, aligned %.2f, aligned 1/4 rate %.2f\n",
                    noNr, errs[0], errs[1], errs[2]);
    }

    // 5b2. Static, dark, noisy scene (deep shadows; on the phone worst towards
    //      the frame edges, where lens shading amplifies the noise): the
    //      motion search must not pick offsets from the noise. Those drag the
    //      grain around from frame to frame ("swimming" shadows with
    //      alignment on, 5 Oct 2026) — an RMS error against a smooth truth
    //      even rewards that smear, so measure the movement: the frame-to-frame
    //      change of the output, blurred over 8x8 px (the size of the waves).
    {
        struct Dark : Scene {
            Vec3 at(int x, int y) const override {
                float t = 0.5f + 0.5f * std::sin(x * 0.05f) * std::cos(y * 0.04f);
                float v = 0.004f + 0.004f * t;
                return {v / 2.0f, v, v / 1.25f};
            }
        };
        const int bx0 = OUT_W / 4, by0 = OUT_H / 4, bw = OUT_W / 2 / 8, bh = OUT_H / 2 / 8;
        auto blocks = [&](const P010& fr) {
            std::vector<double> m(static_cast<size_t>(bw) * bh, 0.0);
            for (int by = 0; by < bh; ++by)
                for (int bxx = 0; bxx < bw; ++bxx) {
                    double sum = 0;
                    for (int y = 0; y < 8; ++y)
                        for (int x = 0; x < 8; ++x) sum += fr.luma(bx0 + bxx * 8 + x, by0 + by * 8 + y);
                    m[static_cast<size_t>(by) * bw + bxx] = sum / 64.0;
                }
            return m;
        };
        double wave[2] = {};
        for (int aligned = 0; aligned < 2; ++aligned) {
            runFrame(gpu, makeNoisyRaw10(Dark(), 300), baseParams(0), nullptr, f); // no history
            FrameParams tp = baseParams(0);
            tp.cleanFlags[1] = 1;
            tp.cleanFlags[3] = aligned;
            tp.noise[0] = 0.8f;
            std::vector<double> prev;
            double sum = 0; int n = 0;
            for (unsigned fr = 0; fr < 14; ++fr) {
                runFrame(gpu, makeNoisyRaw10(Dark(), 301 + fr), tp, nullptr, f);
                std::vector<double> cur = blocks(f);
                if (fr >= 6) { // history settled
                    for (size_t i = 0; i < cur.size(); ++i) { double d = cur[i] - prev[i]; sum += d * d; ++n; }
                }
                prev = std::move(cur);
            }
            wave[aligned] = std::sqrt(sum / n);
        }
        std::printf("  dark static scene, frame-to-frame movement (8x8 px means): TNR unaligned %.2f, aligned %.2f\n",
                    wave[0], wave[1]);
        check(wave[1] < wave[0] * 1.15, "alignment doesn't drag noise around in dark static scenes", wave[1], wave[0] * 1.15);
    }

    // 5c. Negative noise-profile offset (Pixel reports one) must not create
    //     NaNs in dark areas; they used to stick in the history as black streaks.
    {
        struct Dark : Scene { Vec3 at(int, int) const override { return {0.0005f, 0.001f, 0.0008f}; } };
        FrameParams dp = baseParams(0);
        dp.noise[2] = 2e-4f; dp.noise[3] = -1e-5f;
        dp.cleanFlags[1] = 1; dp.cleanFlags[3] = 1; dp.noise[0] = 0.85f; dp.noise[1] = 1.0f;
        std::vector<uint8_t> dark = makeRaw10(Dark());
        for (int i = 0; i < 4; ++i) runFrame(gpu, dark, dp, nullptr, f);
        int y = f.luma(OUT_W / 2, OUT_H / 2);
        check(y > 100 && y < 400 && f.cb(OUT_W / 2, OUT_H / 2) > 480 && f.cr(OUT_W / 2, OUT_H / 2) > 480,
              "negative noise offset: dark frame stays finite and neutral (Y)", y, 200);
    }

    // 5d. Colour ghosting: a red object and a grey wall of similar luma. After
    //     the object leaves, temporal NR must not leave a red trail.
    {
        struct RedThenGrey : Scene {
            bool red;
            explicit RedThenGrey(bool r) : red(r) {}
            Vec3 at(int, int) const override {
                const float grey = 0.18f / 8.0f;
                if (red) return {grey * 2.2f / 2.0f, grey * 0.6f, grey * 0.6f / 1.25f};
                return {grey / 2.0f, grey, grey / 1.25f};
            }
        };
        FrameParams gp = baseParams(0);
        gp.cleanFlags[1] = 1; gp.noise[0] = 0.85f;
        for (int i = 0; i < 6; ++i) runFrame(gpu, makeRaw10(RedThenGrey(true)), gp, nullptr, f);
        runFrame(gpu, makeRaw10(RedThenGrey(false)), gp, nullptr, f);
        int cr = f.cr(OUT_W / 2, OUT_H / 2);
        check(std::abs(cr - 512) <= 4, "no red ghost after the red object leaves (Cr)", cr, 512);
    }

    // 6. Lens model with all-zero distortion is an identity.
    {
        FrameParams lp = baseParams(0);
        lp.lensK[3] = 1; lp.lensF[0] = 1000; lp.lensF[1] = 1000; lp.lensF[2] = W / 2.0f; lp.lensF[3] = H / 2.0f;
        runFrame(gpu, raw, lp, nullptr, f);
        int lY = f.luma(OUT_W / 16, OUT_H / 16);
        check(std::abs(lY - yCode(appleLog(8.0))) <= 3, "zero distortion = identity", lY, yCode(appleLog(8.0)));
    }

    // 8. Detail: sharpening steepens a real edge but barely touches noise.
    {
        struct EdgeScene : Scene {
            Vec3 at(int x, int) const override {
                const float grey = 0.18f / 8.0f * (x > W / 2 + 1 ? 2.0f : 0.5f);
                return {grey / 2.0f, grey, grey / 1.25f};
            }
        };
        auto edgeRaw = makeRaw10(EdgeScene());
        auto maxStep = [&](int level) {
            FrameParams p = baseParams(0);
            p.flags[3] = level;
            p.noise[2] = 2e-4f; p.noise[3] = 2e-6f; // typical phone base-ISO profile (the raw here is noise-free)
            P010 fr{};
            if (!runFrame(gpu, edgeRaw, p, nullptr, fr)) return -1;
            // Acutance: contrast across the edge within +-3 px (overshoot included).
            int lo = 1023, hi = 0;
            for (int x = OUT_W / 2 - 4; x <= OUT_W / 2 + 4; ++x) {
                lo = std::min(lo, fr.luma(x, OUT_H / 2));
                hi = std::max(hi, fr.luma(x, OUT_H / 2));
            }
            return hi - lo;
        };
        int s0 = maxStep(0), s2 = maxStep(2);
        std::printf("  edge contrast: off %d, medium %d\n", s0, s2);
        check(s2 > s0 + 12, "sharpening raises edge contrast", s2, s0 + 12);

        auto noisy = makeNoisyRaw10(TestScene(), 3);
        auto noiseAt = [&](int level) {
            FrameParams p = baseParams(0);
            p.flags[3] = level;
            P010 fr{};
            if (!runFrame(gpu, noisy, p, nullptr, fr)) return -1.0;
            return regionStdDevY(fr, OUT_W / 4, OUT_H / 2, OUT_W / 2, OUT_H / 4);
        };
        double n0 = noiseAt(0), n2 = noiseAt(2);
        check(n2 < n0 * 1.25, "sharpening cores out sensor noise", n2, n0 * 1.25);
    }

    // 9. HQ oversampling: full-res green, area-downsampled.
    {
        auto run = [&](const std::vector<uint8_t>& r, bool hq, P010& out, bool nr = false) {
            FrameParams p = baseParams(0);
            p.flags[3] = hq ? 16 : 0;
            if (nr) { p.noise[1] = 1.0f; } // chroma NR on -> HQ detail is cored against noise
            return runFrame(gpu, r, p, nullptr, out);
        };
        // (a) Flat field: identical with and without HQ.
        P010 a0{}, a1{};
        std::vector<uint8_t> flat = raw;
        run(flat, false, a0);
        std::vector<int> y0;
        for (int x = OUT_W / 4; x < 3 * OUT_W / 4; x += 7) y0.push_back(a0.luma(x, 3 * OUT_H / 4));
        run(flat, true, a1);
        int maxDiff = 0, i = 0;
        for (int x = OUT_W / 4; x < 3 * OUT_W / 4; x += 7) maxDiff = std::max(maxDiff, std::abs(a1.luma(x, 3 * OUT_H / 4) - y0[i++]));
        check(maxDiff <= 2, "HQ leaves flat areas unchanged", maxDiff, 2);

        // (b) Fine detail (period 5 raw px, just resolvable at 1080p-scale output):
        // HQ keeps more of its contrast.
        struct Stripes : Scene {
            Vec3 at(int x, int y) const override {
                const float grey = 0.18f / 8.0f * (1.0f + 0.6f * std::sin(6.2831853f * (x + 0.7f * y) / 5.0f));
                return {grey / 2.0f, grey, grey / 1.25f};
            }
        };
        auto stripes = makeRaw10(Stripes());
        // Lock-in amplitude of the true pattern frequency (real resolved detail),
        // separate from everything else (aliasing, noise).
        auto modulation = [&](bool hq) {
            P010 fr{};
            if (!run(stripes, hq, fr)) return -1.0;
            double ss = 0, sc = 0, mean = 0;
            int n = 0;
            for (int Y = OUT_H / 4; Y < 3 * OUT_H / 4; ++Y)
                for (int X = OUT_W / 4; X < 3 * OUT_W / 4; ++X) { mean += fr.luma(X, Y); ++n; }
            mean /= n;
            for (int Y = OUT_H / 4; Y < 3 * OUT_H / 4; ++Y)
                for (int X = OUT_W / 4; X < 3 * OUT_W / 4; ++X) {
                    double ph = 6.2831853 * ((2 * X + 1) + 0.7 * (2 * Y + 1)) / 5.0; // output px centre in raw px
                    ss += (fr.luma(X, Y) - mean) * std::sin(ph);
                    sc += (fr.luma(X, Y) - mean) * std::cos(ph);
                }
            return 2.0 * std::sqrt(ss * ss + sc * sc) / n;
        };
        double m0 = modulation(false), m1 = modulation(true);
        std::printf("  resolved detail (period 5 px): quad %.1f, HQ %.1f\n", m0, m1);
        check(m1 > m0 * 1.1, "HQ resolves more fine detail", m1, m0 * 1.1);

        // (b2) Detail the sensor captures but the output can't show (period
        // 3.2 raw px: above the output's limit, inside the green sampling
        // limit): it should average out, not alias into false patterns.
        // (Finer than ~2.7 px even the sensor aliases, whatever the path.)
        struct Fine : Scene {
            Vec3 at(int x, int y) const override {
                const float grey = 0.18f / 8.0f * (1.0f + 0.6f * std::sin(6.2831853f * (x + 0.2f * y) / 3.2f));
                return {grey / 2.0f, grey, grey / 1.25f};
            }
        };
        auto fine = makeRaw10(Fine());
        auto alias = [&](bool hq) {
            P010 fr{};
            if (!run(fine, hq, fr)) return -1.0;
            return regionStdDevY(fr, OUT_W / 4, OUT_H / 4, OUT_W / 2, OUT_H / 2);
        };
        double al0 = alias(false), al1 = alias(true);
        std::printf("  aliasing (moire) above output resolution: quad %.1f, HQ %.1f\n", al0, al1);
        check(al1 <= al0 * 1.05, "HQ doesn't add moire", al1, al0 * 1.05);

        // (b3) No halos: a hard 2-stop edge must not overshoot / undershoot.
        {
            struct Edge : Scene {
                Vec3 at(int x, int) const override {
                    const float grey = 0.18f / 8.0f * (x > W / 2 + 1 ? 2.0f : 0.5f);
                    return {grey / 2.0f, grey, grey / 1.25f};
                }
            };
            auto e = makeRaw10(Edge());
            auto ringing = [&](bool hq, int& step) {
                P010 fr{};
                run(e, hq, fr);
                int lo = fr.luma(OUT_W / 2 - 12, OUT_H / 2), hi = fr.luma(OUT_W / 2 + 12, OUT_H / 2);
                int mn = 1023, mx = 0;
                for (int x = OUT_W / 2 - 12; x <= OUT_W / 2 + 12; ++x) {
                    mn = std::min(mn, fr.luma(x, OUT_H / 2));
                    mx = std::max(mx, fr.luma(x, OUT_H / 2));
                }
                step = hi - lo;
                return std::max(lo - mn, mx - hi);
            };
            // Sharpening must still act with HQ on.
            {
                auto contrast = [&](int level) {
                    FrameParams p = baseParams(0);
                    p.flags[3] = 16 | level;
                    p.noise[2] = 2e-4f; p.noise[3] = 2e-6f;
                    P010 fr{};
                    run(e, true, fr); // warm
                    runFrame(gpu, e, p, nullptr, fr);
                    // Steepest step across the edge (HQ's own slight undershoot
                    // already sets the min/max range, so measure the slope).
                    int step = 0;
                    for (int x = OUT_W / 2 - 4; x < OUT_W / 2 + 4; ++x)
                        step = std::max(step, fr.luma(x + 1, OUT_H / 2) - fr.luma(x, OUT_H / 2));
                    return step;
                };
                int c0 = contrast(0), c2 = contrast(2);
                std::printf("  HQ edge slope: sharpening off %d, medium %d\n", c0, c2);
                check(c2 > c0 + 10, "sharpening still works with HQ on", c2, c0 + 10);
            }
            int step0, step1;
            int r0 = ringing(false, step0), r1 = ringing(true, step1);
            std::printf("  edge overshoot: quad %d/%d, HQ %d/%d codes\n", r0, step0, r1, step1);
            (void)r0;
            check(r1 <= step1 / 18, "HQ overshoot stays under ~5.5% of the edge", r1, step1 / 18);
        }

        // (c) Noise with NR on: HQ detail is cored, so noise doesn't jump.
        auto noisy = makeNoisyRaw10(TestScene(), 5);
        auto noise = [&](bool hq) {
            P010 fr{};
            if (!run(noisy, hq, fr, true)) return -1.0;
            return regionStdDevY(fr, OUT_W / 4, OUT_H / 2, OUT_W / 2, OUT_H / 4);
        };
        double n0 = noise(false), n1 = noise(true);
        std::printf("  noise with NR: quad %.2f, HQ %.2f\n", n0, n1);
        check(n1 < n0 * 1.3, "HQ keeps noise under control with NR on", n1, n0 * 1.3);
    }

    // Relative cost (software GPU, indicative only): HQ on vs off.
    {
        auto timeRuns = [&](bool hq) {
            FrameParams p = baseParams(0);
            p.flags[3] = hq ? 16 : 0;
            P010 fr{};
            runFrame(gpu, raw, p, nullptr, fr);
            auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 8; ++i) runFrame(gpu, raw, p, nullptr, fr);
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 8;
        };
        double off = timeRuns(false), on = timeRuns(true);
        std::printf("  frame time (lavapipe): HQ off %.1f ms, HQ on %.1f ms (+%.0f%%)\n", off, on, 100 * (on / off - 1));
    }

    // 10. Benchmark tools: the opt-in experiments and the pass-cost probes (a
    //     pass, or part of one, dispatched an extra time) must run; probes
    //     must not change the output, and the printed differences show what
    //     each experiment changes in the recording (0 = identical).
    {
        FrameParams ap = baseParams(0);
        ap.flags[3] = 16 | 1;
        ap.cleanFlags[0] = 1; ap.cleanFlags[1] = 1; ap.cleanFlags[3] = 1;
        ap.noise[0] = 0.7f; ap.noise[1] = 0.5f; ap.noise[2] = 2e-4f; ap.noise[3] = 2e-6f;
        // Vignetting like a phone lens (gain 1 in the centre, ~3.5 in the corners, green rows
        // differing slightly), so per-block lens-shading lookups show up in the comparison.
        std::vector<float> vignette(33 * 25 * 4);
        for (int r = 0; r < 25; ++r)
            for (int c = 0; c < 33; ++c) {
                float dx = (c - 16) / 16.0f, dy = (r - 12) / 12.0f, d2 = 0.5f * (dx * dx + dy * dy);
                float gch[4] = {1 + 3.0f * d2, 1 + 2.4f * d2, 1 + 2.45f * d2, 1 + 2.7f * d2};
                for (int k = 0; k < 4; ++k) vignette[(r * 33 + c) * 4 + k] = gch[k];
            }
        FrameParams vp = ap;
        vp.quadInfo[2] = 33; vp.quadInfo[3] = 25;
        auto runSeq = [&](int exps, int repeat, std::vector<uint16_t>& out, bool shaded = false) {
            gpu.setExperiments(exps);
            gpu.setRepeatPass(repeat);
            P010 fr{};
            bool ok = runFrame(gpu, raw, baseParams(0), nullptr, fr); // temporal NR off: every run starts without history
            for (unsigned i = 0; i < 4; ++i)
                ok = runFrame(gpu, makeNoisyRaw10(TestScene(), 40 + i), shaded ? vp : ap, shaded ? &vignette : nullptr, fr) && ok;
            out.assign(fr.y, fr.y + OUT_W * OUT_H * 3 / 2);
            return ok;
        };
        auto maxDiff = [](const std::vector<uint16_t>& a, const std::vector<uint16_t>& b) {
            int d = 0;
            for (size_t i = 0; i < a.size(); ++i) d = std::max(d, std::abs((a[i] >> 6) - (b[i] >> 6)));
            return d;
        };
        std::vector<uint16_t> cur, other;
        bool ok = runSeq(0, -1, cur);
        {
            // HQ lens shading: the default (map interpolated from the loaded
            // region's corners, 32x16-quad tiles) against the exact per-pixel
            // reference. Same output without vignetting; with it, a few dozen
            // codes at most at a few pixels near map-cell boundaries (the
            // test map's cells are 40 px, the phone's ~125: worst case here).
            // Until 0.13.2 one value per 32x32 block was 92 codes off.
            ok = runSeq(VulkanEngine::kExpHqExactShading, -1, other) && ok;
            int dFlat = maxDiff(cur, other);
            std::vector<uint16_t> shadedCur, shadedExact;
            ok = runSeq(0, -1, shadedCur, true) && runSeq(VulkanEngine::kExpHqExactShading, -1, shadedExact, true) && ok;
            int dShaded = maxDiff(shadedCur, shadedExact);
            double sum = 0; size_t over2 = 0;
            for (size_t i = 0; i < shadedCur.size(); ++i) {
                int d = std::abs((shadedCur[i] >> 6) - (shadedExact[i] >> 6));
                sum += d; over2 += d > 2;
            }
            double mean = sum / shadedCur.size(), pctOver2 = 100.0 * over2 / shadedCur.size();
            std::printf("  HQ shading vs exact reference: no vignetting %d codes; with vignetting max %d, mean %.3f, %.3f%% > 2 codes\n",
                        dFlat, dShaded, mean, pctOver2);
            check(dFlat == 0, "HQ shading matches the exact reference without vignetting", dFlat, 0);
            check(dShaded <= 100, "HQ shading: no gross error with vignetting (<= 100 codes)", dShaded, 100);
            check(mean <= 0.25 && pctOver2 <= 0.1, "HQ shading close to the exact reference with vignetting (mean, > 2 codes)",
                  mean, 0.25);
        }
        int repeatDiff = 0;
        for (int pass = 0; pass <= 8; ++pass) {
            ok = runSeq(0, pass, other) && ok;
            repeatDiff = std::max(repeatDiff, maxDiff(cur, other));
        }
#if VESPER_NPU_FRAME_PATH
        // Phase 1B: NPU NR experiment (double-buffered, fence-gated, strict frameId matching).
        // Measure camera-thread call time on the frame that enables kExpNpuNr (no drainAll/waitIdle).
        {
            const uint64_t lateBefore = gpu.npuLateFrames();
            gpu.npuRunner().setArtificialDelayFrames(1);
            gpu.setExperiments(VulkanEngine::kExpNpuNr);
            const auto tToggle0 = std::chrono::steady_clock::now();
            P010 npuFr{};
            bool nok = runFrame(gpu, makeNoisyRaw10(TestScene(), 40), ap, nullptr, npuFr);
            const double toggleMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tToggle0).count();
            // Run a short moving pan sequence with artificial 1-frame NPU delay.
            // Because option (b) only accepts results matching the current frameId,
            // every delayed frame falls back to the normal GPU path with 0 ghosting.
            struct NpuPan : Scene {
                int shift;
                explicit NpuPan(int s) : shift(s) {}
                Vec3 at(int x, int y) const override {
                    int sx = x - shift;
                    float v = static_cast<float>(0.08 + 0.06 * std::sin(sx * 0.09) * std::cos(y * 0.07) +
                                                 ((sx / 32 + y / 32) % 2 ? 0.03 : 0.0));
                    return {v, v, v};
                }
            };
            std::vector<uint16_t> panNormal, panDelayed;
            FrameParams panP = baseParams(0);
            panP.cleanFlags[1] = 1;
            panP.cleanFlags[3] = 1;
            panP.noise[0] = 0.7f;
            panP.noise[1] = 0.5f;
            gpu.setExperiments(0);
            runFrame(gpu, raw, baseParams(0), nullptr, npuFr);
            for (int f = 0; f < 5; ++f) {
                ok = runFrame(gpu, makeNoisyRaw10(NpuPan(f * 12), 100 + f), panP, nullptr, npuFr) && ok;
            }
            panNormal.assign(npuFr.y, npuFr.y + OUT_W * OUT_H * 3 / 2);

            gpu.setExperiments(VulkanEngine::kExpNpuNr);
            gpu.npuRunner().setArtificialDelayFrames(1);
            runFrame(gpu, raw, baseParams(0), nullptr, npuFr);
            for (int f = 0; f < 5; ++f) {
                ok = runFrame(gpu, makeNoisyRaw10(NpuPan(f * 12), 100 + f), panP, nullptr, npuFr) && ok;
            }
            panDelayed.assign(npuFr.y, npuFr.y + OUT_W * OUT_H * 3 / 2);
            const int panDiff = maxDiff(panNormal, panDelayed);
            const uint64_t lateDelta = gpu.npuLateFrames() - lateBefore;
            gpu.npuRunner().setArtificialDelayFrames(0);
            std::printf("  NPU NR (kExpNpuNr, shaders=%s): toggle frame %.2f ms, delayed pan max diff = %d codes, late frames = %llu\n",
                        gpu.npuShadersAvailable() ? "yes" : "no", toggleMs, panDiff,
                        static_cast<unsigned long long>(lateDelta));
            check(nok && gpu.npuShadersAvailable(), "NPU NR shaders compiled and experiment frame runs", gpu.npuShadersAvailable(), 1);
            check(panDiff == 0, "NPU NR moving pan with 1-frame delay falls back cleanly (0 codes, no ghosting)", panDiff, 0);
        }
#else
        std::printf("  NPU NR frame path compiled out (VESPER_NPU_FRAME_PATH=0, Phase 1A branch)\n");
#endif
        gpu.setExperiments(0);
        gpu.setRepeatPass(-1);
        check(ok, "benchmark experiments and pass-cost probe frames run", ok, 1);
        check(repeatDiff == 0, "pass-cost probes (a pass run twice) leave the output unchanged", repeatDiff, 0);
    }

    // 8. AI noise reduction (0.34.0): the frame path with a C++ stand-in for the
    //    NPU worker (the real one is Kotlin + LiteRT). The model input/output are
    //    int8 NHWC [1, H, W, 4] like the trained model's.
    {
        VulkanEngine::AiNrModel model;
        model.width = W / 2;
        model.height = H / 2;
        model.inScale = 24.0f / 127.0f; model.inZeroPoint = 0;
        model.outScale = 1.0f / 127.0f; model.outZeroPoint = 0;
        model.grainScale = 6; model.hpMax = 24; model.zMax = 255;
        const float aiS = 1e-4f, aiO = 3.3e-5f; // test noise: +-1% uniform (O); a little shot noise so the GAT is defined
        std::atomic<int> workerMode{0};          // 0: grain 0 (no change), 1: grain = whole detail (a 5x5 blur)
        std::atomic<bool> workerStop{false}, workerOn{false};
        std::thread worker([&] {
            while (!workerStop) {
                if (!workerOn) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); continue; }
                uint64_t fid = 0, gen = 0;
                int slot = gpu.aiNextJob(20, &fid, &gen);
                if (slot < 0) continue;
                size_t n = 0;
                auto* in = static_cast<const int8_t*>(gpu.aiBuffer(slot, 0, &n));
                auto* o = static_cast<int8_t*>(gpu.aiBuffer(slot, 1, nullptr));
                if (in && o) {
                    for (size_t i = 0; i < n; ++i) {
                        float hp = (in[i] - model.inZeroPoint) * model.inScale;
                        float g = workerMode == 1 ? hp / model.grainScale : 0.0f;
                        o[i] = static_cast<int8_t>(std::clamp(std::lround(g / model.outScale + model.outZeroPoint), -128L, 127L));
                    }
                }
                gpu.aiJobDone(slot, fid, 0.1, in && o);
            }
        });
        auto waitDone = [&](uint64_t n) {
            for (int i = 0; i < 2000 && gpu.aiStats().done < n; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return gpu.aiStats().done >= n;
        };
        struct AiPan : Scene {
            int shift;
            explicit AiPan(int s) : shift(s) {}
            Vec3 at(int x, int y) const override {
                int sx = x - shift;
                float v = static_cast<float>(0.08 + 0.06 * std::sin(sx * 0.09) * std::cos(y * 0.07) +
                                             ((sx / 32 + y / 32) % 2 ? 0.03 : 0.0));
                return {v * 0.6f, v, v * 0.8f};
            }
        };
        FrameParams panP = baseParams(0);
        panP.cleanFlags[1] = 1; panP.cleanFlags[3] = 1; // TNR + alignment
        panP.noise[0] = 0.7f; panP.noise[1] = 0.5f;     // chroma NR on
        panP.flags[3] |= 16;                            // HQ
        constexpr int kFrames = 8;
        std::vector<std::vector<uint8_t>> pans;
        for (int k = 0; k < kFrames; ++k) pans.push_back(makeNoisyRaw10(AiPan(k * 10), 200 + k));
        // Reference: today's path.
        auto normalRun = [&](const FrameParams& p, std::vector<std::vector<uint16_t>>& outs) {
            P010 fr{};
            bool ok = runFrame(gpu, raw, baseParams(0), nullptr, fr); // resets temporal history
            outs.clear();
            for (int k = 0; k < kFrames; ++k) {
                ok = runFrame(gpu, pans[k], p, nullptr, fr) && ok;
                outs.emplace_back(fr.y, fr.y + OUT_W * OUT_H * 3 / 2);
            }
            return ok;
        };
        // The same frames with AI NR on: frame k's output arrives at call k + kAiDelay.
        auto aiRun = [&](const FrameParams& p, bool withWorker, std::vector<std::vector<uint16_t>>& outs, int& tsErrors,
                         int exps = 0) {
            gpu.setExperiments(exps);
            gpu.setAiNr(1.0f, model, true);
            uint64_t done0 = gpu.aiStats().done;
            int64_t rts = 0;
            std::vector<uint16_t> o;
            bool ok = aiStep(gpu, raw, baseParams(0), 1000, false, nullptr, &rts, aiS, aiO); // switches on (not recording)
            ok = gpu.aiStats().active && ok;
            uint64_t calls = 1;
            if (withWorker) ok = waitDone(done0 + calls) && ok;
            outs.clear();
            tsErrors = 0;
            for (int k = 0; k < kFrames + VulkanEngine::kAiDelay; ++k) {
                const int src = std::min(k, kFrames - 1);
                ok = aiStep(gpu, pans[src], p, 2000 + k, true, &o, &rts, aiS, aiO) && ok;
                ++calls;
                if (withWorker) ok = waitDone(done0 + calls) && ok;
                const int shown = k - VulkanEngine::kAiDelay; // -1: the reset frame
                if (shown >= -1 && rts != (shown < 0 ? 1000 : 2000 + shown)) ++tsErrors;
                if (k < VulkanEngine::kAiDelay - 1) { if (!o.empty()) ++tsErrors; continue; }
                if (shown >= 0) outs.push_back(o);
            }
            gpu.setAiNr(0.0f, model, false);
            gpu.setExperiments(0);
            ok = aiStep(gpu, raw, baseParams(0), 9000, false, nullptr, &rts, aiS, aiO) && ok; // switches off
            ok = !gpu.aiStats().active && ok;
            return ok;
        };
        auto diffStats = [](const std::vector<std::vector<uint16_t>>& a, const std::vector<std::vector<uint16_t>>& b,
                            int& maxD, double& meanD) {
            maxD = 0; double sum = 0; size_t n = 0;
            for (size_t f = 0; f < std::min(a.size(), b.size()); ++f)
                for (size_t i = 0; i < std::min(a[f].size(), b[f].size()); ++i) {
                    int d = std::abs((a[f][i] >> 6) - (b[f][i] >> 6));
                    maxD = std::max(maxD, d); sum += d; ++n;
                }
            meanD = n ? sum / n : 0;
            return a.size() == b.size() && n > 0;
        };
        std::vector<std::vector<uint16_t>> ref, ai;
        int tsErr = 0, maxD = 0;
        double meanD = 0;
        bool ok = normalRun(panP, ref);
        // A: the NPU never answers: every frame falls back to today's processing, byte for byte.
        const uint64_t late0 = gpu.aiStats().late;
        ok = aiRun(panP, false, ai, tsErr) && ok;
        bool same = diffStats(ref, ai, maxD, meanD);
        std::printf("  AI NR, NPU never answers: %zu frames, max diff %d codes, late %llu, timestamp errors %d\n", ai.size(), maxD,
                    static_cast<unsigned long long>(gpu.aiStats().late - late0), tsErr);
        check(ok && same && maxD == 0, "AI NR: late NPU results fall back to the normal path (0 codes)", maxD, 0);
        check(tsErr == 0, "AI NR: rendered timestamps are those of the frame kAiDelay calls earlier", tsErr, 0);
        // B: a model that finds no grain: same as the normal path without chroma NR, up to the GAT round trip.
        FrameParams noChroma = panP;
        noChroma.noise[1] = 0.0f;
        ok = normalRun(noChroma, ref) && ok;
        workerOn = true;
        workerMode = 0;
        const uint64_t used0 = gpu.aiStats().used;
        ok = aiRun(panP, true, ai, tsErr) && ok;
        same = diffStats(ref, ai, maxD, meanD);
        const uint64_t used = gpu.aiStats().used - used0;
        std::printf("  AI NR, zero-grain model: max diff %d codes, mean %.3f vs no chroma NR; NPU results used %llu\n", maxD, meanD,
                    static_cast<unsigned long long>(used));
        check(ok && same && used >= static_cast<uint64_t>(kFrames), "AI NR: NPU results are used when on time", static_cast<double>(used), kFrames);
        check(meanD <= 0.3 && maxD <= 16, "AI NR: zero grain leaves the picture as it was (mean, max codes)", meanD, 0.3);
        check(tsErr == 0, "AI NR: timestamps with the worker", tsErr, 0);
        {
            // GPU A/B experiment: the AI GPU steps without the NPU = the zero-grain model.
            workerOn = false;
            std::vector<std::vector<uint16_t>> gpuOnly;
            int e2 = 0, maxG = 0;
            double meanG = 0;
            ok = aiRun(panP, false, gpuOnly, e2, VulkanEngine::kExpAiGpuOnly) && ok;
            bool sameG = diffStats(ai, gpuOnly, maxG, meanG);
            std::printf("  AI NR GPU steps only (kExpAiGpuOnly) vs zero-grain NPU stand-in: max diff %d codes\n", maxG);
            check(ok && sameG && maxG == 0 && e2 == 0, "AI NR: GPU-only experiment = zero-grain model", maxG, 0);
            workerOn = true;
        }
        // C: grain = all of the 5x5 detail (a blur): the noise must go down.
        FrameParams still = baseParams(0); // TNR / chroma NR off, grey: noise is only what the model leaves
        std::vector<std::vector<uint8_t>> greys;
        for (int k = 0; k < kFrames; ++k) greys.push_back(makeNoisyRaw10(TestScene(), 300 + k));
        auto greyStd = [&](int mode) {
            workerMode = mode;
            std::swap(pans, greys);
            std::vector<std::vector<uint16_t>> outs;
            int e = 0;
            bool r = aiRun(still, true, outs, e);
            std::swap(pans, greys);
            if (!r || outs.empty()) return -1.0;
            P010 fr{outs.back().data(), outs.back().data() + OUT_W * OUT_H};
            return regionStdDevY(fr, OUT_W / 8, OUT_H * 5 / 8, OUT_W * 3 / 4, OUT_H / 4);
        };
        const double stdZero = greyStd(0), stdBlur = greyStd(1);
        std::printf("  AI NR, grey noise (Y std): zero-grain model %.2f, blur model %.2f\n", stdZero, stdBlur);
        check(stdZero > 0 && stdBlur > 0 && stdBlur < 0.6 * stdZero, "AI NR: removing the model's grain lowers the noise", stdBlur,
              0.6 * stdZero);
        {
            // 0.35.3: a very dark scene whose noise dips below black. The AI path must keep
            // the camera's average colour (0.35.1 cut the below-black values: dark areas
            // turned blue on the phone). Mean Y / Cb / Cr of the AI output vs the normal path.
            struct Dark : Scene {
                // Whole raw DN (2, 4, 3 above black): the noise-free frame is exact.
                Vec3 at(int, int) const override { return {2.0f / 959.0f, 4.0f / 959.0f, 3.0f / 959.0f}; }
            };
            std::vector<std::vector<uint8_t>> darks;
            for (int k = 0; k < kFrames; ++k) darks.push_back(makeNoisyRaw10(Dark(), 400 + k));
            FrameParams dp = baseParams(0);
            dp.exposure[0] = 64.0f; dp.exposure[3] = std::log2(64.0f / 0.18f); // lift the shadows into view
            dp.camToRec2020[0] = dp.camToRec2020[5] = dp.camToRec2020[10] = 64.0f;
            std::swap(pans, darks);
            std::vector<std::vector<uint16_t>> normal, blur;
            ok = normalRun(dp, normal) && ok;
            P010 truthFr{};
            ok = runFrame(gpu, makeRaw10(Dark()), dp, nullptr, truthFr) && ok;
            std::vector<uint16_t> truth(truthFr.y, truthFr.y + OUT_W * OUT_H * 3 / 2);
            workerMode = 1;
            int e3 = 0;
            ok = aiRun(dp, true, blur, e3) && ok;
            std::swap(pans, darks);
            auto means = [](const std::vector<uint16_t>& f) {
                double y = 0, cb = 0, cr = 0;
                const int x0 = OUT_W / 8, x1 = OUT_W * 7 / 8, y0 = OUT_H / 8, y1 = OUT_H * 7 / 8;
                for (int yy = y0; yy < y1; ++yy)
                    for (int x = x0; x < x1; ++x) {
                        y += f[yy * OUT_W + x] >> 6;
                        cb += f[OUT_W * OUT_H + (yy / 2) * OUT_W + (x / 2) * 2] >> 6;
                        cr += f[OUT_W * OUT_H + (yy / 2) * OUT_W + (x / 2) * 2 + 1] >> 6;
                    }
                const double n = double(x1 - x0) * (y1 - y0);
                return std::array<double, 3>{y / n, cb / n, cr / n};
            };
            if (!normal.empty() && !blur.empty()) {
                // The Log curve makes a noisy average darker (and the toe clips), so the
                // noise-free frame is the reference, not the normal path.
                auto t = means(truth), a = means(normal.back()), b = means(blur.back());
                std::printf("  AI NR on a very dark scene: mean Y/Cb/Cr noise-free %.1f/%.1f/%.1f, normal %.1f/%.1f/%.1f, AI %.1f/%.1f/%.1f\n",
                            t[0], t[1], t[2], a[0], a[1], a[2], b[0], b[1], b[2]);
                // Noise here is 3-5x the signal: what both paths leave of it shifts colour through
                // the Log toe, so the AI path must be no worse than the normal one (the 0.35.1
                // cut-at-zero bug lifted blue/red far more: numpy +56 % B on very dark grey).
                const double aiErr = std::max(std::fabs(b[1] - t[1]), std::fabs(b[2] - t[2]));
                const double normalErr = std::max(std::fabs(a[1] - t[1]), std::fabs(a[2] - t[2]));
                check(aiErr <= normalErr + 3.0, "AI NR: very dark colour no further from noise-free than the normal path (+3 codes)",
                      aiErr, normalErr + 3.0);
                check(std::fabs(b[0] - t[0]) <= std::fabs(a[0] - t[0]) + 1.0,
                      "AI NR: very dark areas no further from noise-free brightness than the normal path", std::fabs(b[0] - t[0]),
                      std::fabs(a[0] - t[0]) + 1.0);
            } else {
                check(false, "AI NR dark scene frames", 0, 1);
            }
        }
        workerStop = true;
        worker.join();
        check(ok, "AI NR frames run", ok, 1);
    }

    // 7. Ring: many frames in a row must all complete (fence/slot reuse).
    for (int i = 0; i < 12; ++i) {
        if (!runFrame(gpu, raw, baseParams(0), nullptr, f)) { std::puts("FAIL ring reuse"); ++failures; break; }
    }

    gpu.release();
    std::printf(failures ? "%d GPU FAILURES\n" : "all GPU pipeline tests passed\n", failures);
    return failures ? 1 : 0;
}
