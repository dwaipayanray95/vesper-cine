// C ABI used by Dart FFI (lib/services/vesper_native.dart) plus the one JNI
// entry point MainActivity uses to hand over the viewfinder Surface.
#include "camera_engine.h"
#include "app_log.h"
#include "audio_meter.h"
#include "color_science.h"
#include "dng_writer.h"
#include "focus_controller.h"
#include "gyroflow.h"
#include "imu_logger.h"
#include "iso_analysis.h"
#include "recorder.h"
#include "sensor_calib.h"
#include "vulkan_engine.h"

#include <android/native_window_jni.h>
#include <android/thermal.h>
#include <dlfcn.h>
#include <jni.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <iterator>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <cstdio>
#include <string>
#include <vector>

using namespace vesper;

namespace {

struct Settings {
    int cropMode = 0;        // 0 = 16:9, 1 = 4:3 open gate
    int resolution = 0;      // 0 = 1080p, 1 = UHD
    int monitoringMode = 1;  // 0 log, 1 Rec.709, 2 false colour, 3 peaking, 4 zebras
    float zebra = 0.95f;     // fraction of sensor clip
    float peaking = 0.06f;   // Apple Log code-value gradient
    int sharpening = 1;      // detail enhancement 0 off, 1 low, 2 medium, 3 high
    bool oversampling = true; // HQ: full-res green luma, area-downsampled (green.comp)
    float headroomStops = 5.5f; // stops of highlight headroom above 18% grey -> clip
    double shutterAngle = 180.0;
    int64_t fixedExposureNs = 0; // > 0: shutter set as a speed, not an angle
    bool awbAuto = false;        // follow the HAL's (Google) AWB neutral point
    bool lensCorrection = true;  // undo lens distortion like the stock camera
    bool hotPixelFix = true;
    float temporalNr = 0.0f;     // 0 = off, else max blend weight toward history (0.5..0.85)
    bool nrAlignment = true;     // warp history by a per-tile motion field before blending
    float chromaNr = 0.0f;       // 0 = off, 1 = full chroma smoothing
    int meterMode = 0;           // 0 = centre-weighted (+ face priority), 1 = spot at (meterX, meterY)
    float meterX = 0.5f, meterY = 0.5f; // output-normalised
    int32_t iso = 100;
    ColorState color;
};

std::unique_ptr<CameraEngine> gCamera;
std::unique_ptr<VulkanEngine> gGpu;
std::unique_ptr<Recorder> gRecorder;
// Audio (0.30.0): chosen input device (AudioDeviceInfo id, 0 = system choice) and the
// preview level monitor, which runs only while streaming and not recording (UI thread).
std::atomic<int32_t> gAudioDevice{0};
std::atomic<bool> gAudioMonitorWanted{false};
std::mutex gAudioMonitorMutex;
AudioMonitor gAudioMonitor;

void stopAudioMonitor() {
    std::lock_guard<std::mutex> lk(gAudioMonitorMutex);
    gAudioMonitor.stop();
}
ImuLogger gImu; // Gyroflow motion log of the current take (own thread, see imu_logger.h)

// Set by vesper_set_gyroflow_target() before a take, consumed by vesper_start_recording().
struct GyroTarget {
    std::string base;       // path without extension in app storage (the app publishes the files after the take)
    std::string videoName;  // the mp4's display name
    std::string brand, model, appVersion;
};
GyroTarget gGyroTarget;  // gStateMutex
std::string gGyroOrientationOverride; // gStateMutex; "" = automatic (developer setting)
GyroTarget gGyroTake;    // the running take's copy (camera thread reads it; written before the logger starts)
ColorPipeline gColor;

std::mutex gStateMutex;
Settings gSettings;

// Raw centre-patch metering (camera thread writes, WB lock reads), gStateMutex.
Vec3 gCentreRaw{0, 0, 0};

// Whole-frame exposure statistics for the auto-exposure assist (gStateMutex).
struct MeterStats {
    double logMeanG = 0;   // mean of ln(green), green normalised 0..1 of clip
    double p995 = 0;       // 99.5th percentile of the brightest channel per quad
    int64_t exposureNs = 0;
    int32_t iso = 0;
    bool valid = false;
    bool spot = false;          // measured with a spot around the tapped point
    bool faceValid = false;     // a face was found and measured separately
    double faceLogMeanG = 0;
};
MeterStats gMeter;

// Geometry of the last rendered frame, used to map taps and faces (gStateMutex).
struct FrameGeometry {
    float crop[4] = {0, 0, 1, 1};   // raw px
    float sensorMap[4] = {1, 1, 0, 0};
    int rot = 0;
    float faceNorm[4] = {0, 0, 0, 0}; // largest face in output-normalised coords (w == 0: none)
    float focusDiopters = 0;
    int afState = 0;
};
FrameGeometry gGeom;

// Chart calibration (tools/calibration). gStateMutex.
struct ColorProfile { int count = 0; Mat3 fm[2]; float kelvin[2] = {5600, 5600}; };
ColorProfile gProfile;
bool gProfileEnabled = true;
std::string gCalibrationRequest;  // base path for the next frame dump ("" = none)
std::string gCalibrationDevice;
std::string gCalibrationSaved;    // last written base path (reported in status)

// Per-device sensor profile (assets/sensor_profiles, tools/calibration/sensor.py
// --profile), gStateMutex: measured / HAL dark noise (O) and shot-noise slope
// (S) per ISO, and the static hot-pixel map in pre-correction array coordinates.
struct SensorProfile {
    std::vector<float> isos, noiseFactors;          // O
    std::vector<float> shotIsos, shotFactors;       // S (only with NR Character SMOOTH)
    std::vector<float> aiShotIsos, aiShotFactors;   // S, always: the AI noise reducer needs the true noise
    std::vector<int32_t> defects;   // x, y pairs
    int version = 0;
};
SensorProfile gSensorProfile;
std::atomic<double> gRecordQuality{1.0}; // Recording Quality bitrate multiplier

struct NoiseFactors { float s = 1.0f, o = 1.0f; };

NoiseFactors sensorNoiseFactorLocked(int iso) {
    const SensorProfile& p = gSensorProfile;
    return {static_cast<float>(noiseFactorAt(p.shotIsos, p.shotFactors, iso)),
            static_cast<float>(noiseFactorAt(p.isos, p.noiseFactors, iso))};
}

// AI noise reduction (0.34.0): the measured noise whatever NR Character is set
// (the model was trained on the calibrated S and O).
NoiseFactors aiNoiseFactorLocked(int iso) {
    const SensorProfile& p = gSensorProfile;
    return {static_cast<float>(noiseFactorAt(p.aiShotIsos, p.aiShotFactors, iso)),
            static_cast<float>(noiseFactorAt(p.isos, p.noiseFactors, iso))};
}

std::string jsonEscape(const std::string& in);

DngCalibration withProfile(DngCalibration cal) {
    if (gProfileEnabled && gProfile.count > 0) {
        cal.profileCount = gProfile.count;
        for (int i = 0; i < gProfile.count; ++i) {
            cal.profileMatrix[i] = gProfile.fm[i];
            cal.profileKelvin[i] = gProfile.kelvin[i];
        }
    }
    return cal;
}

std::string jsonArray(const float* v, size_t n) {
    std::string s = "[";
    char b[32];
    for (size_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof(b), "%s%.7g", i ? "," : "", v[i]);
        s += b;
    }
    return s + "]";
}

// Noise model the GPU passes use (clean / align / render): SENSOR_NOISE_PROFILE
// averaged over channels, with fallbacks where the HAL omits it or reports a
// non-positive value; both terms times the sensor profile's measured correction
// for this ISO (Pixel 10: the HAL's S is ~2.3x too low at every ISO, its O
// 2-2.7x too low from ISO ~960; sweeps of 5/6 Oct).
void engineNoise(const CaptureMetadata& m, NoiseFactors f, float& s, float& o) {
    s = (m.noiseS > 0 ? m.noiseS : 2e-4f) * f.s; // typical phone sensor at base ISO if the HAL omits it
    o = (m.noiseO > 0 ? m.noiseO : 2e-6f) * f.o;
}

NoiseFactors sensorNoiseFactor(int iso) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    return sensorNoiseFactorLocked(iso);
}

// A RAW frame copied off the camera thread (calibration captures and sweeps).
struct CapturedFrame {
    std::vector<uint8_t> data;
    CaptureMetadata meta;
    int width = 0, height = 0, rowStride = 0;
};

CapturedFrame copyFrame(const RawFrame& f) {
    CapturedFrame c;
    c.data.assign(f.data, f.data + std::min(static_cast<size_t>(f.rowStride) * f.height, f.size));
    c.meta = *f.meta;
    c.width = f.width;
    c.height = f.height;
    c.rowStride = f.rowStride;
    return c;
}

int rotationDegrees();

// What the app had applied when a frame was captured.
struct CaptureState {
    std::string device;
    float kelvin = 5600, tint = 0;
    Vec3 cameraNeutral{1, 1, 1};
    Mat3 forwardMatrix = mat3Identity();
    int rotation = 0;
};

CaptureState captureState(const Settings& s, const std::string& device) {
    CaptureState st;
    st.device = device;
    st.kelvin = s.color.kelvin;
    st.tint = s.color.tint;
    st.cameraNeutral = s.color.cameraNeutral;
    st.forwardMatrix = gColor.forwardMatrixFor(s.color.kelvin);
    st.rotation = rotationDegrees();
    return st;
}

// Raw px -> pre-correction array px (as onFrame): binned readouts scale
// uniformly, the 16:9 readout is also a centred vertical crop.
void rawToArrayMap(const SensorInfo& info, int width, int height, float out[4]) {
    const float aw = info.preWidth > 0 ? static_cast<float>(info.preWidth) : static_cast<float>(width);
    const float ah = info.preHeight > 0 ? static_cast<float>(info.preHeight) : static_cast<float>(height);
    const float sx = aw / width;
    out[0] = sx;
    out[1] = sx;
    out[2] = 0.0f;
    out[3] = std::max(0.0f, (ah - height * sx) * 0.5f);
}

// Analog / digital split of an ISO as the HAL reports it (SENSOR_MAX_ANALOG_SENSITIVITY).
void isoSplit(const SensorInfo& info, int iso, double& analogIso, double& digitalGain) {
    analogIso = info.maxAnalogIso > 0 ? std::min(iso, info.maxAnalogIso) : iso;
    digitalGain = analogIso > 0 ? iso / analogIso : 1.0;
}

// SENSOR_NOISE_PROFILE per logical site [R, Gr, Gb, B] x (S, O); the HAL
// lists CFA channels in 2x2 row-major order (as BLACK_LEVEL_PATTERN).
std::string noiseSitesJson(const CaptureMetadata& m, int cfa) {
    double v[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    for (int i = 0; i < 4 && m.noiseChannels > 0; ++i) {
        int ch = m.noiseChannels >= 4 ? i : 0;
        int site = cfaSite(cfa, i & 1, i >> 1);
        v[site * 2] = m.noiseProfile[ch * 2];
        v[site * 2 + 1] = m.noiseProfile[ch * 2 + 1];
    }
    std::string s = "[";
    char b[64];
    for (int i = 0; i < 8; ++i) {
        std::snprintf(b, sizeof(b), "%s%.9g", i ? "," : "", v[i]);
        s += b;
    }
    return s + "]";
}

std::string doublesJson(const double* v, int n) {
    std::string s = "[";
    char b[64];
    for (int i = 0; i < n; ++i) {
        std::snprintf(b, sizeof(b), "%s%.9g", i ? "," : "", v[i]);
        s += b;
    }
    return s + "]";
}

// Per-frame facts that change with the settings (also one per sweep step).
std::string frameMetaJson(const CaptureMetadata& m, const SensorInfo& info) {
    double analogIso, digital;
    isoSplit(info, m.iso, analogIso, digital);
    float es, eo;
    engineNoise(m, sensorNoiseFactor(m.iso), es, eo);
    std::string j;
    char b[512];
    std::snprintf(b, sizeof(b), "\"iso\":%d,\"exposureNs\":%lld,\"frameDurationNs\":%lld,\"timestampNs\":%lld,"
                  "\"analogIso\":%.1f,\"digitalGain\":%.4f,\"whiteLevel\":%.1f,\"focusDiopters\":%.4f,"
                  "\"noiseS\":%.9g,\"noiseO\":%.9g,\"engineNoiseS\":%.9g,\"engineNoiseO\":%.9g,\"noiseChannels\":%d,",
                  m.iso, static_cast<long long>(m.exposureNs), static_cast<long long>(m.frameDurationNs),
                  static_cast<long long>(m.timestampNs), analogIso, digital, m.whiteLevel, m.focusDiopters, m.noiseS, m.noiseO,
                  es, eo, m.noiseChannels);
    j += b;
    j += "\"blackLevel\":" + jsonArray(m.blackLevel, 4) + ",";
    j += "\"noiseProfile\":" + doublesJson(m.noiseProfile, 2 * m.noiseChannels) + ",";
    j += "\"noiseProfileSites\":" + noiseSitesJson(m, info.cfa) + ",";
    j += "\"halNeutral\":" + jsonArray(m.neutral.data(), 3);
    return j;
}

// Static sensor facts: geometry, ranges, factory calibration.
std::string sensorInfoJson(const SensorInfo& info, int width, int height) {
    const DngCalibration& cal = info.calibration;
    float map[4];
    rawToArrayMap(info, width, height, map);
    std::string j;
    char b[512];
    std::snprintf(b, sizeof(b), "\"cfa\":%d,\"arrayWidth\":%d,\"arrayHeight\":%d,\"minIso\":%d,\"maxIso\":%d,\"maxAnalogIso\":%d,"
                  "\"minExposureNs\":%lld,\"maxExposureNs\":%lld,\"staticWhiteLevel\":%d,\"sensorOrientation\":%d,"
                  "\"aperture\":%.3f,\"focalLength\":%.3f,\"illuminantCodes\":[%d,%d],\"factoryIlluminantKelvin\":[%.0f,%.0f],",
                  info.cfa, info.preWidth, info.preHeight, info.minIso, info.maxIso, info.maxAnalogIso,
                  static_cast<long long>(info.minExposureNs), static_cast<long long>(info.maxExposureNs), info.whiteLevel,
                  info.orientation, info.aperture, info.focalLength, info.illuminant1Code, info.illuminant2Code,
                  cal.illuminant1Kelvin, cal.illuminant2Kelvin);
    j += b;
    j += "\"staticBlackLevel\":" + jsonArray(info.blackLevel, 4) + ",";
    j += "\"sensorMap\":" + jsonArray(map, 4) + ",";
    j += "\"colorMatrix1\":" + jsonArray(cal.colorMatrix1.data(), 9) + ",";
    j += "\"colorMatrix2\":" + jsonArray(cal.colorMatrix2.data(), 9) + ",";
    j += "\"calibration1\":" + jsonArray(cal.calibration1.data(), 9) + ",";
    j += "\"calibration2\":" + jsonArray(cal.calibration2.data(), 9) + ",";
    j += "\"factoryForwardMatrix1\":" + jsonArray(cal.forwardMatrix1.data(), 9) + ",";
    j += "\"factoryForwardMatrix2\":" + jsonArray(cal.forwardMatrix2.data(), 9) + ",";
    j += "\"lensDistortion\":" + jsonArray(info.distortion, 5) + ",";
    j += "\"lensIntrinsics\":" + jsonArray(info.intrinsics, 5);
    return j;
}

std::string localDateTime(const char* fmt) {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_r(&t, &tm);
    char b[32];
    std::strftime(b, sizeof(b), fmt, &tm);
    return b;
}

// Writes <base>.raw10 (the RAW10 plane as delivered), <base>.json (everything
// tools/calibration needs to linearise it exactly like the GPU, plus the HAL's
// noise profile, gain split and AWB) and <base>.dng (any raw developer).
bool writeCaptureFiles(const std::string& base, const CapturedFrame& c, const CaptureState& st) {
    const CaptureMetadata& m = c.meta;
    const SensorInfo& info = gCamera->sensorInfo();
    FILE* rf = std::fopen((base + ".raw10").c_str(), "wb");
    if (!rf) {
        vesperLog(ANDROID_LOG_ERROR, "Vesper", "calibration capture: cannot write %s", base.c_str());
        return false;
    }
    std::fwrite(c.data.data(), 1, c.data.size(), rf);
    std::fclose(rf);

    std::string j = "{";
    char b[512];
    std::snprintf(b, sizeof(b), "\"format\":\"vesper-calibration-capture/2\",\"device\":\"%s\",\"cameraId\":\"%s\","
                  "\"width\":%d,\"height\":%d,\"rowStride\":%d,\"kelvin\":%.0f,\"tint\":%.1f,\"rotation\":%d,",
                  jsonEscape(st.device).c_str(), jsonEscape(gCamera->cameraId()).c_str(), c.width, c.height, c.rowStride,
                  st.kelvin, st.tint, st.rotation);
    j += b;
    j += sensorInfoJson(info, c.width, c.height) + ",";
    j += frameMetaJson(m, info) + ",";
    j += "\"cameraNeutral\":" + jsonArray(st.cameraNeutral.data(), 3) + ",";
    j += "\"forwardMatrix\":" + jsonArray(st.forwardMatrix.data(), 9) + ",";
    std::snprintf(b, sizeof(b), "\"shadingCols\":%d,\"shadingRows\":%d,", m.shadingCols, m.shadingRows);
    j += b;
    j += "\"shadingMap\":" + jsonArray(m.shadingMap.data(), m.shadingMap.size()) + "}";
    FILE* jf = std::fopen((base + ".json").c_str(), "w");
    if (!jf) return false;
    std::fwrite(j.data(), 1, j.size(), jf);
    std::fclose(jf);

    DngImageInfo d;
    d.width = c.width;
    d.height = c.height;
    d.rowStride = c.rowStride;
    d.cfa = info.cfa;
    std::copy(m.blackLevel, m.blackLevel + 4, d.black);
    d.white = m.whiteLevel;
    const DngCalibration& cal = info.calibration;
    d.colorMatrix1 = cal.colorMatrix1;
    d.colorMatrix2 = cal.colorMatrix2;
    d.calibration1 = cal.calibration1;
    d.calibration2 = cal.calibration2;
    d.forwardMatrix1 = cal.forwardMatrix1;
    d.forwardMatrix2 = cal.forwardMatrix2;
    d.haveColorMatrix2 = cal.haveColorMatrix2;
    d.haveForwardMatrix1 = cal.haveForwardMatrix1;
    d.haveForwardMatrix2 = cal.haveForwardMatrix2;
    d.illuminant1 = info.illuminant1Code;
    d.illuminant2 = info.illuminant2Code;
    // AsShotNeutral: the HAL's (Google) AWB neutral when it reports one, else the app's white balance.
    const bool halWb = m.neutral[0] > 0 && m.neutral[1] > 0 && m.neutral[2] > 0;
    for (int i = 0; i < 3; ++i) d.asShotNeutral[i] = halWb ? m.neutral[i] : st.cameraNeutral[i];
    std::copy(m.noiseProfile, m.noiseProfile + 8, d.noiseProfile);
    d.noiseChannels = m.noiseChannels;
    d.exposureNs = m.exposureNs;
    d.iso = m.iso;
    d.fNumber = info.aperture;
    d.focalLength = info.focalLength;
    d.orientation = st.rotation == 90 ? 6 : st.rotation == 180 ? 3 : st.rotation == 270 ? 8 : 1;
    d.model = st.device;
    d.uniqueModel = "Google " + st.device + " camera " + gCamera->cameraId();
    d.dateTime = localDateTime("%Y:%m:%d %H:%M:%S");
    if (!m.shadingMap.empty()) {
        d.shading = m.shadingMap.data();
        d.shadingCols = m.shadingCols;
        d.shadingRows = m.shadingRows;
    }
    rawToArrayMap(info, c.width, c.height, d.sensorMap);
    d.arrayWidth = info.preWidth > 0 ? static_cast<float>(info.preWidth) : static_cast<float>(c.width);
    d.arrayHeight = info.preHeight > 0 ? static_cast<float>(info.preHeight) : static_cast<float>(c.height);
    std::string err;
    if (!writeDng(base + ".dng", c.data.data(), d, &err))
        vesperLog(ANDROID_LOG_ERROR, "Vesper", "calibration capture: DNG failed (%s)", err.c_str());
    vesperLog(ANDROID_LOG_INFO, "Vesper", "Calibration frame saved: %s (.raw10/.json/.dng), ISO %d, %.3f ms", base.c_str(),
              m.iso, m.exposureNs * 1e-6);
    return true;
}

Vec3 gAwbNeutral{0, 0, 0};

// Output-normalised (upright) <-> crop-normalised (unrotated raw), mirroring rawPosFor() in render.comp.
void outputToCrop(int rot, float ox, float oy, float& u, float& v) {
    if (rot == 90)       { u = oy;     v = 1 - ox; }
    else if (rot == 180) { u = 1 - ox; v = 1 - oy; }
    else if (rot == 270) { u = 1 - oy; v = ox; }
    else                 { u = ox;     v = oy; }
}
void cropToOutput(int rot, float u, float v, float& ox, float& oy) {
    if (rot == 90)       { ox = 1 - v; oy = u; }
    else if (rot == 180) { ox = 1 - u; oy = 1 - v; }
    else if (rot == 270) { ox = v;     oy = 1 - u; }
    else                 { ox = u;     oy = v; }
}

// Same lens model as distort() in render.comp, in raw px.
void distortRaw(const SensorInfo& s, const float map[4], float& x, float& y) {
    float ax = x * map[0] + map[2], ay = y * map[1] + map[3];
    float px = (ax - s.intrinsics[2]) / s.intrinsics[0], py = (ay - s.intrinsics[3]) / s.intrinsics[1];
    float r2 = px * px + py * py;
    float radial = 1 + r2 * (s.distortion[0] + r2 * (s.distortion[1] + r2 * s.distortion[2]));
    float dx = px * radial + 2 * s.distortion[3] * px * py + s.distortion[4] * (r2 + 2 * px * px);
    float dy = py * radial + s.distortion[3] * (r2 + 2 * py * py) + 2 * s.distortion[4] * px * py;
    x = (dx * s.intrinsics[0] + s.intrinsics[2] - map[2]) / map[0];
    y = (dy * s.intrinsics[1] + s.intrinsics[3] - map[3]) / map[1];
}
bool gHaveCentreSample = false;

// Frame statistics, camera thread only (published under gStateMutex).
int64_t gLastTimestampNs = 0;
int64_t gCameraDrops = 0;
double gMeasuredFps = 0;
int gRawW = 0, gRawH = 0;

void outputSize(const Settings& s, int& w, int& h) {
    const bool uhd = s.resolution == 1;
    if (s.cropMode == 1) { w = uhd ? 3840 : 1920; h = uhd ? 2880 : 1440; }
    else                 { w = uhd ? 3840 : 1920; h = uhd ? 2160 : 1080; }
}

// Upright output = raw rotated by (sensor orientation - display rotation).
// The UI runs in either landscape (Surface.ROTATION_90 or ROTATION_270); the
// activity reports changes via nativeSetDisplayRotation. While recording the
// rotation is frozen so a clip never flips mid-take.
std::atomic<int> gDisplayRotation{90};
int gRecordingRotation = -1; // frame thread only: rotation captured at record start

int rotationDegrees() {
    return ((gCamera->sensorInfo().orientation - gDisplayRotation.load()) % 360 + 360) % 360;
}

// Never call into the camera while holding gStateMutex: the camera's frame
// callback takes gStateMutex while holding the camera's own locks.
void applyShutter() {
    double angle;
    int32_t iso;
    int64_t fixed;
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        angle = gSettings.shutterAngle;
        iso = gSettings.iso;
        fixed = gSettings.fixedExposureNs;
    }
    int64_t ns = fixed > 0 ? fixed : static_cast<int64_t>(angle / 360.0 / gCamera->frameRate() * 1e9);
    gCamera->setExposure(ns, iso);
}

void setColorLocked(const ColorState& c) { gSettings.color = c; }

// Mean of a 128x128 raw patch at the frame centre, per channel, skipping
// clipped pixels — what a camera's own AWB statistics block measures.
float gWbPoint[2] = {0.5f, 0.5f}; // eyedropper sample point, output-normalised (gStateMutex)
void outputToRawPx(const FrameGeometry& g, float ox, float oy, float& rx, float& ry);

// Raw R/G/B of a small patch around the eyedropper point (frame centre by
// default), shading-corrected, before white balance. Feeds tap-to-pick WB.
void meterCentre(const RawFrame& f) {
    const CaptureMetadata& m = *f.meta;
    const SensorInfo& info = gCamera->sensorInfo();
    const int cfa = info.cfa;
    FrameGeometry geo;
    float px, py;
    bool lensCorrection;
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        geo = gGeom;
        px = gWbPoint[0];
        py = gWbPoint[1];
        lensCorrection = gSettings.lensCorrection;
    }
    float rx, ry;
    outputToRawPx(geo, px, py, rx, ry);
    // The viewfinder is lens-corrected: sample where that point came from on the sensor.
    if (lensCorrection && info.hasDistortion) distortRaw(info, geo.sensorMap, rx, ry);
    const int half = std::max(16, f.width / 80) & ~3; // ~2.5% of the frame wide
    const int x0 = std::clamp(static_cast<int>(rx) - half, 0, std::max(0, f.width - 2 * half)) & ~3;
    const int y0 = std::clamp(static_cast<int>(ry) - half, 0, std::max(0, f.height - 2 * half)) & ~1;
    // Per-channel lens shading gain at the patch (the map spans the sensor array).
    float gain[4] = {1, 1, 1, 1};
    if (!info.lensShadingApplied && m.shadingCols > 0 && m.shadingRows > 0 &&
        m.shadingMap.size() >= static_cast<size_t>(m.shadingCols * m.shadingRows * 4)) {
        float ax = (x0 + half) * geo.sensorMap[0] + geo.sensorMap[2];
        float ay = (y0 + half) * geo.sensorMap[1] + geo.sensorMap[3];
        int gx = std::clamp(static_cast<int>(std::lround(ax / std::max(1, info.preWidth) * (m.shadingCols - 1))), 0, m.shadingCols - 1);
        int gy = std::clamp(static_cast<int>(std::lround(ay / std::max(1, info.preHeight) * (m.shadingRows - 1))), 0, m.shadingRows - 1);
        for (int c = 0; c < 4; ++c) gain[c] = m.shadingMap[(gy * m.shadingCols + gx) * 4 + c];
    }
    double sum[3] = {0, 0, 0};
    int count[3] = {0, 0, 0};
    for (int y = y0; y < y0 + 2 * half && y < f.height; ++y) {
        const uint8_t* row = f.data + static_cast<size_t>(y) * f.rowStride;
        for (int x = x0; x < x0 + 2 * half && x + 3 < f.width; x += 4) {
            const uint8_t* g = row + (x / 4) * 5;
            if (g + 5 > f.data + f.size) return;
            for (int i = 0; i < 4; ++i) {
                int dn = (g[i] << 2) | ((g[4] >> (2 * i)) & 3);
                int site = cfaSite(cfa, x + i, y);
                if (dn >= m.whiteLevel - 1) continue;
                double v = (dn - m.blackLevel[site]) / (m.whiteLevel - m.blackLevel[site]) * gain[site];
                int ch = site == 0 ? 0 : (site == 3 ? 2 : 1);
                sum[ch] += v;
                ++count[ch];
            }
        }
    }
    if (!count[0] || !count[1] || !count[2]) return;
    std::lock_guard<std::mutex> lk(gStateMutex);
    gCentreRaw = {static_cast<float>(sum[0] / count[0]), static_cast<float>(sum[1] / count[1]), static_cast<float>(sum[2] / count[2])};
    gHaveCentreSample = true;
}

std::atomic<bool> gExposureRamping{false}; // auto-exposure glide in progress
int gNativeBaseIso = 0, gNativeHcgIso = 0; // measured native ISOs (Settings > Native ISO Analysis), gStateMutex

// --- Scopes -----------------------------------------------------------------
// Luma histogram + waveform of the recorded signal (Apple Log Y', BT.2020
// weights), computed from a sparse raw grid in output orientation so the
// waveform's x axis matches the viewfinder. Only while the overlay is shown.
constexpr int kHistBins = 64, kWaveCols = 128, kWaveBins = 64, kWaveRows = 72;
std::atomic<bool> gScopesEnabled{false};
std::mutex gScopeMutex;
float gHist[kHistBins];                 // normalised to the tallest bin
float gWave[kWaveCols * kWaveBins];     // fraction of each column's samples per bin
bool gScopesValid = false;

float appleLogEncode(float x) {
    const float R0 = -0.05641088f, Rt = 0.01f, c = 47.28711236f;
    const float beta = 0.00964052f, gamma = 0.08550479f, delta = 0.69336945f;
    if (x >= Rt) return gamma * std::log2(x + beta) + delta;
    if (x >= R0) return c * (x - R0) * (x - R0);
    return 0.0f;
}

void computeScopes(const RawFrame& f) {
    const CaptureMetadata& m = *f.meta;
    const SensorInfo& info = gCamera->sensorInfo();
    FrameGeometry geo;
    ColorState color;
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        geo = gGeom;
        color = gSettings.color;
    }
    const bool shade = !info.lensShadingApplied && m.shadingCols > 0 && m.shadingRows > 0 &&
                       m.shadingMap.size() >= static_cast<size_t>(m.shadingCols * m.shadingRows * 4);
    static int hist[kHistBins];
    static int wave[kWaveCols * kWaveBins];
    std::fill(std::begin(hist), std::end(hist), 0);
    std::fill(std::begin(wave), std::end(wave), 0);
    int colN[kWaveCols] = {};
    for (int col = 0; col < kWaveCols; ++col) {
        for (int row = 0; row < kWaveRows; ++row) {
            float rx, ry;
            outputToRawPx(geo, (col + 0.5f) / kWaveCols, (row + 0.5f) / kWaveRows, rx, ry);
            int x = static_cast<int>(rx) & ~1, y = static_cast<int>(ry) & ~1;
            if (x < 0 || y < 0 || x + 1 >= f.width || y + 1 >= f.height) continue;
            float gain[4] = {1, 1, 1, 1};
            if (shade) {
                float ax = x * geo.sensorMap[0] + geo.sensorMap[2], ay = y * geo.sensorMap[1] + geo.sensorMap[3];
                int gx = std::clamp(static_cast<int>(ax / std::max(1, info.preWidth) * (m.shadingCols - 1) + 0.5f), 0, m.shadingCols - 1);
                int gy = std::clamp(static_cast<int>(ay / std::max(1, info.preHeight) * (m.shadingRows - 1) + 0.5f), 0, m.shadingRows - 1);
                for (int c = 0; c < 4; ++c) gain[c] = m.shadingMap[(gy * m.shadingCols + gx) * 4 + c];
            }
            float rgb[3] = {0, 0, 0};
            for (int k = 0; k < 4; ++k) {
                int px = x + (k & 1), py = y + (k >> 1);
                const uint8_t* grp = f.data + static_cast<size_t>(py) * f.rowStride + (px / 4) * 5;
                if (grp + 5 > f.data + f.size) return;
                int i = px & 3;
                int dn = (grp[i] << 2) | ((grp[4] >> (2 * i)) & 3);
                int site = cfaSite(info.cfa, px, py);
                float v = std::max(0.0f, (dn - m.blackLevel[site]) / (m.whiteLevel - m.blackLevel[site])) * gain[site];
                int ch = site == 0 ? 0 : (site == 3 ? 2 : 1);
                rgb[ch] += ch == 1 ? 0.5f * v : v;
            }
            float cam[3];
            for (int c = 0; c < 3; ++c) cam[c] = std::min(rgb[c] * color.wbGains[c], 1.0f); // highlight clip, as unpack.comp
            float y2020 = 0;
            const float w[3] = {0.2627f, 0.6780f, 0.0593f};
            for (int r = 0; r < 3; ++r) {
                float lin = color.camToRec2020[r * 3] * cam[0] + color.camToRec2020[r * 3 + 1] * cam[1] + color.camToRec2020[r * 3 + 2] * cam[2];
                y2020 += w[r] * appleLogEncode(lin);
            }
            float code = std::clamp(y2020, 0.0f, 1.0f);
            ++hist[std::min(kHistBins - 1, static_cast<int>(code * kHistBins))];
            ++wave[col * kWaveBins + std::min(kWaveBins - 1, static_cast<int>(code * kWaveBins))];
            ++colN[col];
        }
    }
    int maxBin = 1;
    for (int b = 0; b < kHistBins; ++b) maxBin = std::max(maxBin, hist[b]);
    std::lock_guard<std::mutex> lk(gScopeMutex);
    for (int b = 0; b < kHistBins; ++b) gHist[b] = static_cast<float>(hist[b]) / maxBin;
    for (int col = 0; col < kWaveCols; ++col)
        for (int b = 0; b < kWaveBins; ++b)
            gWave[col * kWaveBins + b] = colN[col] ? static_cast<float>(wave[col * kWaveBins + b]) / colN[col] : 0.0f;
    gScopesValid = true;
}

// Whole-frame metering on a sparse grid of 2x2 quads (~12k samples), from
// raw data before white balance: log-average green for mid-tones and the
// 99.5th percentile of each quad's brightest channel for highlight clipping.
// Raw (unrotated) pixel position of an upright, output-normalised point.
void outputToRawPx(const FrameGeometry& g, float ox, float oy, float& rx, float& ry) {
    float u, v;
    outputToCrop(g.rot, ox, oy, u, v);
    rx = g.crop[0] + u * g.crop[2];
    ry = g.crop[1] + v * g.crop[3];
}

// Whole-frame metering on a sparse grid of 2x2 quads (~12k samples), from raw
// data before white balance:
//  * centre-weighted log-average of green (the frame centre counts ~4x the corners);
//  * the largest detected face measured separately (face priority);
//  * spot mode: a tight Gaussian around the tapped point;
//  * the 99.5th percentile of each quad's brightest channel for highlight protection.
void meterFrame(const RawFrame& f) {
    const CaptureMetadata& m = *f.meta;
    const int cfa = gCamera->sensorInfo().cfa;
    FrameGeometry geo;
    int mode;
    float spotX, spotY;
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        geo = gGeom;
        mode = gSettings.meterMode;
        spotX = gSettings.meterX;
        spotY = gSettings.meterY;
    }
    float cx = geo.crop[0] + geo.crop[2] * 0.5f, cy = geo.crop[1] + geo.crop[3] * 0.5f;
    float halfW = std::max(1.0f, geo.crop[2] * 0.5f), halfH = std::max(1.0f, geo.crop[3] * 0.5f);
    float spotRx = cx, spotRy = cy;
    if (mode == 1) outputToRawPx(geo, spotX, spotY, spotRx, spotRy);
    // Face rectangle (pre-correction array px) -> raw px.
    const SensorInfo& info = gCamera->sensorInfo();
    bool face = m.face[2] > m.face[0];
    float fx0 = 0, fy0 = 0, fx1 = 0, fy1 = 0;
    if (face) {
        float sx = geo.sensorMap[0] > 0 ? geo.sensorMap[0] : 1.0f;
        fx0 = (m.face[0] - info.preLeft - geo.sensorMap[2]) / sx;
        fx1 = (m.face[2] - info.preLeft - geo.sensorMap[2]) / sx;
        fy0 = (m.face[1] - info.preTop - geo.sensorMap[3]) / sx;
        fy1 = (m.face[3] - info.preTop - geo.sensorMap[3]) / sx;
    }

    constexpr int kBins = 512;
    int hist[kBins] = {};
    double logSum = 0, wSum = 0, faceSum = 0;
    int n = 0, faceN = 0;
    const int step = std::max(8, (f.width / 128) & ~3);
    for (int y = step / 2 & ~1; y + 1 < f.height; y += step) {
        for (int x = step / 2 & ~3; x + 1 < f.width; x += step) {
            float g = 0, mx = 0;
            for (int k = 0; k < 4; ++k) {
                int px = x + (k & 1), py = y + (k >> 1);
                const uint8_t* grp = f.data + static_cast<size_t>(py) * f.rowStride + (px / 4) * 5;
                if (grp + 5 > f.data + f.size) return;
                int i = px & 3;
                int dn = (grp[i] << 2) | ((grp[4] >> (2 * i)) & 3);
                int site = cfaSite(cfa, px, py);
                float v = std::max(0.0f, (dn - m.blackLevel[site]) / (m.whiteLevel - m.blackLevel[site]));
                if (site == 1 || site == 2) g += 0.5f * v;
                mx = std::max(mx, v);
            }
            const double lg = std::log(std::max(g, 1e-4f));
            double w;
            if (mode == 1) {
                // Spot: sigma = 5% of the frame width around the tapped point.
                double dx = (x - spotRx) / (0.05 * geo.crop[2]), dy = (y - spotRy) / (0.05 * geo.crop[2]);
                w = std::exp(-0.5 * (dx * dx + dy * dy)) + 1e-4;
            } else {
                double dx = (x - cx) / halfW, dy = (y - cy) / halfH;
                w = 0.25 + 0.75 * std::exp(-(dx * dx + dy * dy) / (2 * 0.35 * 0.35));
            }
            logSum += w * lg;
            wSum += w;
            if (face && x >= fx0 && x <= fx1 && y >= fy0 && y <= fy1) { faceSum += lg; ++faceN; }
            ++hist[std::min(kBins - 1, static_cast<int>(mx * (kBins - 1)))];
            ++n;
        }
    }
    if (n == 0 || wSum <= 0) return;
    int target = static_cast<int>(n * 0.995), acc = 0, bin = kBins - 1;
    for (int b = 0; b < kBins; ++b) { acc += hist[b]; if (acc >= target) { bin = b; break; } }
    if (gExposureRamping) return; // mid-transition frames would mislead the next AE pass
    std::lock_guard<std::mutex> lk(gStateMutex);
    gMeter = {logSum / wSum, static_cast<double>(bin) / (kBins - 1), m.exposureNs, m.iso, true};
    gMeter.spot = mode == 1;
    gMeter.faceValid = mode == 0 && faceN >= 4;
    gMeter.faceLogMeanG = faceN ? faceSum / faceN : 0;
}

// --- Smooth focus -----------------------------------------------------------
// FocusController (focus_controller.cpp) decides where the lens goes; this
// worker feeds it one sample per camera frame and commands the lens. The lens
// is driven from its own thread, never from the camera frame thread, which
// holds camera locks the lens command also needs.
struct FocusSample { double dt = 0; };
std::mutex gFocusMutex;
std::condition_variable gFocusCv;
FocusController gFocus;
bool gFocusHasSample = false;
FocusSample gFocusSample;
bool gFocusLocked = false;         // lens held (AF-L)
ExposureRamp gExpRamp;             // smooth auto-exposure transition (gFocusMutex)
int64_t gExpRampFinalNs = 0;       // what to store in settings when it ends
int32_t gExpRampFinalIso = 0;
bool gExpRampFixed = false;        // final exposure is a fixed time (not the shutter angle)
std::thread gFocusThread;
bool gFocusQuit = false;

double diopterToP(double d) {
    double maxD = gCamera ? gCamera->sensorInfo().minFocusDiopters : 0;
    return maxD > 0 ? std::sqrt(std::clamp(d / maxD, 0.0, 1.0)) : 0;
}
double pToDiopter(double p) {
    double maxD = gCamera ? gCamera->sensorInfo().minFocusDiopters : 0;
    return p * p * maxD;
}

void focusThreadMain() {
    double lastCmd = -1;
    std::unique_lock<std::mutex> lk(gFocusMutex);
    while (!gFocusQuit) {
        gFocusCv.wait(lk, [] { return gFocusQuit || gFocusHasSample; });
        if (gFocusQuit) break;
        FocusSample s = gFocusSample;
        gFocusHasSample = false;
        if (gExpRamp.active()) {
            double t, iso;
            bool more = gExpRamp.update(s.dt, t, iso);
            int64_t finalNs = gExpRampFinalNs;
            int32_t finalIso = gExpRampFinalIso;
            bool fixed = gExpRampFixed;
            lk.unlock();
            if (more) {
                if (gCamera) gCamera->setExposure(static_cast<int64_t>(t), static_cast<int32_t>(std::lround(iso)));
            } else {
                {
                    std::lock_guard<std::mutex> sl(gStateMutex);
                    gSettings.iso = finalIso;
                    if (fixed) gSettings.fixedExposureNs = finalNs;
                    gMeter.valid = false; // meter again only at the settled exposure
                }
                if (gCamera) applyShutter();
                gExposureRamping = false;
            }
            lk.lock();
        }
        if (!gFocus.active()) continue;
        double cmd = gFocus.update(s.dt);
        lk.unlock();
        if (std::fabs(cmd - lastCmd) > 1e-4 && gCamera) gCamera->setFocusDistance(static_cast<float>(pToDiopter(cmd)));
        lastCmd = cmd;
        lk.lock();
    }
}

void feedFocus(double frameSeconds) {
    bool active;
    {
        std::lock_guard<std::mutex> lk(gFocusMutex);
        active = gFocus.active() || gExpRamp.active();
    }
    if (!active) return;
    FocusSample s;
    s.dt = frameSeconds;
    {
        std::lock_guard<std::mutex> lk(gFocusMutex);
        gFocusSample = s;
        gFocusHasSample = true;
    }
    gFocusCv.notify_one();
}

void cancelExposureRamp() {
    std::lock_guard<std::mutex> lk(gFocusMutex);
    gExpRamp.cancel();
    gExposureRamping = false;
}

void ensureFocusThread() {
    if (gFocusThread.joinable()) return;
    gFocusQuit = false;
    gFocusThread = std::thread(focusThreadMain);
}

// --- Native ISO analysis ----------------------------------------------------
// Dark-frame ISO sweep (lens covered): at each ISO, the dark noise of the green
// pixels in a central patch; iso_analysis.cpp turns that into base / HCG ISOs.
struct SweepState {
    std::mutex mutex;
    std::condition_variable cv;
    bool collecting = false;
    int skip = 0;                       // frames to ignore after an ISO change (pipeline latency)
    int64_t exposureNs = 0;
    std::vector<IsoSample> frames;      // this step's measurements
    std::string resultPath, error, outPath, device;
    bool cancel = false;
};
SweepState gSweep;
std::atomic<float> gSweepProgress{-1.0f}; // -1 idle, 0..1 running
std::thread gSweepThread;

// Mean and (outlier-trimmed) std of the green pixels in a central 512x512 raw
// patch, as a fraction of the black..white range.
bool darkStats(const RawFrame& f, IsoSample& out) {
    const CaptureMetadata& m = *f.meta;
    const int cfa = gCamera->sensorInfo().cfa;
    const int half = std::min({256, f.width / 4, f.height / 4}) & ~3;
    const int x0 = (f.width / 2 - half) & ~3, y0 = (f.height / 2 - half) & ~1;
    auto pass = [&](double centre, double limit, double& mean, double& sd) {
        double sum = 0, sq = 0;
        long n = 0;
        for (int y = y0; y < y0 + 2 * half; ++y) {
            const uint8_t* row = f.data + static_cast<size_t>(y) * f.rowStride;
            for (int x = x0; x < x0 + 2 * half; x += 4) {
                const uint8_t* g = row + (x / 4) * 5;
                if (g + 5 > f.data + f.size) return;
                for (int i = 0; i < 4; ++i) {
                    int site = cfaSite(cfa, x + i, y);
                    if (site != 1 && site != 2) continue;
                    int dn = (g[i] << 2) | ((g[4] >> (2 * i)) & 3);
                    double v = (dn - m.blackLevel[site]) / (m.whiteLevel - m.blackLevel[site]);
                    if (limit > 0 && std::fabs(v - centre) > limit) continue; // hot pixels
                    sum += v;
                    sq += v * v;
                    ++n;
                }
            }
        }
        if (n < 100) { mean = 0; sd = 0; return; }
        mean = sum / n;
        sd = std::sqrt(std::max(0.0, sq / n - mean * mean));
    };
    double mean, sd;
    pass(0, 0, mean, sd);
    if (!(sd > 0)) return false;
    pass(mean, 5 * sd, mean, sd);
    if (!(sd > 0)) return false;
    out.iso = m.iso;
    out.mean = mean;
    out.sigma = sd;
    return true;
}

void feedSweep(const RawFrame& f) {
    std::lock_guard<std::mutex> lk(gSweep.mutex);
    if (!gSweep.collecting) return;
    if (gSweep.skip > 0) { --gSweep.skip; return; }
    if (std::llabs(f.meta->exposureNs - gSweep.exposureNs) > gSweep.exposureNs / 20) return;
    IsoSample s;
    if (darkStats(f, s)) gSweep.frames.push_back(s);
    if (gSweep.frames.size() >= 4) {
        gSweep.collecting = false;
        gSweep.cv.notify_all();
    }
}

void applyShutter();

void isoSweepMain() {
    const SensorInfo info = gCamera->sensorInfo();
    const double frameNs = 1e9 / gCamera->frameRate();
    const int64_t exposureNs = static_cast<int64_t>(std::min(20e6, frameNs * 0.9));
    std::vector<int> isos;
    for (double iso = info.minIso; iso < info.maxIso * 0.98; iso *= std::cbrt(2.0)) isos.push_back(static_cast<int>(std::lround(iso)));
    isos.push_back(info.maxIso);
    std::vector<IsoSample> samples;
    std::string error;
    for (size_t i = 0; i < isos.size(); ++i) {
        {
            std::lock_guard<std::mutex> lk(gSweep.mutex);
            if (gSweep.cancel) { error = "cancelled"; break; }
            gSweep.frames.clear();
            gSweep.exposureNs = exposureNs;
            gSweep.skip = 5;
            gSweep.collecting = true;
        }
        gCamera->setExposure(exposureNs, isos[i]);
        std::unique_lock<std::mutex> lk(gSweep.mutex);
        gSweep.cv.wait_for(lk, std::chrono::seconds(3), [] { return !gSweep.collecting || gSweep.cancel; });
        gSweep.collecting = false;
        if (gSweep.frames.size() >= 2) {
            // Median frame by sigma; the ISO the camera actually applied.
            auto fr = gSweep.frames;
            std::sort(fr.begin(), fr.end(), [](const IsoSample& a, const IsoSample& b) { return a.sigma < b.sigma; });
            IsoSample med = fr[fr.size() / 2];
            if (samples.empty() || med.iso > samples.back().iso) samples.push_back(med);
        }
        lk.unlock();
        gSweepProgress = static_cast<float>(i + 1) / isos.size();
    }
    applyShutter(); // back to the user's exposure

    IsoAnalysis a;
    if (error.empty()) {
        a = analyzeIsoSweep(samples, info.maxAnalogIso);
        if (!a.valid) error = a.error;
    }
    std::string path;
    {
        std::lock_guard<std::mutex> lk(gSweep.mutex);
        path = gSweep.outPath;
    }
    if (error.empty()) {
        std::string j = "{\"format\":\"vesper-iso-analysis/1\",\"device\":\"" + jsonEscape(gSweep.device) + "\",\"cameraId\":\"" +
                        jsonEscape(gCamera->cameraId()) + "\",";
        char b[256];
        std::snprintf(b, sizeof(b), "\"minIso\":%d,\"maxIso\":%d,\"maxAnalogIso\":%d,\"exposureNs\":%lld,\"baseIso\":%d,\"hcgIso\":%d,\"digitalFromIso\":%d,",
                      info.minIso, info.maxIso, info.maxAnalogIso, static_cast<long long>(exposureNs), a.baseIso, a.hcgIso, a.digitalFromIso);
        j += b;
        j += "\"nativeIsos\":[";
        for (size_t i = 0; i < a.nativeIsos.size(); ++i) j += (i ? "," : "") + std::to_string(a.nativeIsos[i]);
        j += "],\"steps\":[";
        for (size_t i = 0; i < samples.size(); ++i) {
            std::snprintf(b, sizeof(b), "%s{\"iso\":%d,\"sigma\":%.6g,\"mean\":%.6g,\"inputNoise\":%.4f}", i ? "," : "", samples[i].iso,
                          samples[i].sigma, samples[i].mean, a.inputNoise[i]);
            j += b;
        }
        j += "]}";
        FILE* fp = std::fopen(path.c_str(), "w");
        if (!fp) {
            error = "could not write result";
        } else {
            std::fputs(j.c_str(), fp);
            std::fclose(fp);
        }
        vesperLog(ANDROID_LOG_INFO, "Vesper", "ISO analysis: base %d, HCG %d, digital from %d (%zu steps)", a.baseIso, a.hcgIso,
                            a.digitalFromIso, samples.size());
    }
    for (const auto& x : samples)
        vesperLog(ANDROID_LOG_INFO, "Vesper", "  ISO %5d dark sigma %.6f mean %.5f", x.iso, x.sigma, x.mean);
    std::lock_guard<std::mutex> lk(gSweep.mutex);
    gSweep.error = error;
    gSweep.resultPath = error.empty() ? path : "";
    gSweepProgress = -1.0f;
}

// --- Sensor calibration sweeps (tools/calibration/sensor.py) ------------------
// Dark (lens covered) and White (flat field: white paper over the lens, aimed
// at daylight). The camera steps through ISOs and shutter speeds; at each step
// a burst of kCalBurst frames is copied off the camera thread and reduced by
// analyzeSensorStep() (sensor_calib.cpp) on a worker while the camera already
// settles on the next step. Result: one JSON of a few MB, plus one reference
// frame (<base>_ref.raw10/.json/.dng).
constexpr int kCalBurst = 4;

struct CalSweepState {
    std::mutex mutex;
    std::condition_variable cv;
    bool collecting = false;
    int skip = 0, want = 0;
    int64_t exposureNs = 0;
    int32_t iso = 0;
    std::vector<CapturedFrame> frames;
    bool cancel = false;
    int kind = 0;                        // 0 dark, 1 white
    std::string base, device, error, result, stage;
};
CalSweepState gCal;
std::atomic<float> gCalProgress{-1.0f}; // -1 idle, 0..1 running
std::thread gCalThread;

void feedCalSweep(const RawFrame& f) {
    std::lock_guard<std::mutex> lk(gCal.mutex);
    if (!gCal.collecting) return;
    if (gCal.skip > 0) { --gCal.skip; return; }
    const CaptureMetadata& m = *f.meta;
    // Steps are >= 1 stop apart, so +-25% tells them apart even where the HAL
    // rounds very short exposures to its line time.
    if (std::llabs(m.exposureNs - gCal.exposureNs) > gCal.exposureNs / 4 + 1000) return;
    if (std::abs(m.iso - gCal.iso) > std::max(1, gCal.iso / 33)) return;
    if (!gCal.frames.empty() && (gCal.frames[0].meta.exposureNs != m.exposureNs || gCal.frames[0].meta.iso != m.iso))
        gCal.frames.clear();
    gCal.frames.push_back(copyFrame(f));
    if (static_cast<int>(gCal.frames.size()) >= gCal.want) {
        gCal.collecting = false;
        gCal.cv.notify_all();
    }
}

// Sets the exposure and waits for `n` frames that carry it (false: timeout / cancel).
bool calCollect(int64_t exposureNs, int iso, int n, std::vector<CapturedFrame>& out) {
    {
        std::lock_guard<std::mutex> lk(gCal.mutex);
        if (gCal.cancel) return false;
        gCal.frames.clear();
        gCal.exposureNs = exposureNs;
        gCal.iso = iso;
        gCal.want = n;
        gCal.skip = 1;
        gCal.collecting = true;
    }
    gCamera->setExposure(exposureNs, iso);
    std::unique_lock<std::mutex> lk(gCal.mutex);
    gCal.cv.wait_for(lk, std::chrono::seconds(4), [] { return !gCal.collecting || gCal.cancel; });
    gCal.collecting = false;
    out = std::move(gCal.frames);
    gCal.frames.clear();
    return static_cast<int>(out.size()) >= n && !gCal.cancel;
}

struct CalStep {
    int iso = 0;
    int64_t exposureNs = 0;
    int stop = 0;         // White: stops relative to the metered "half of clip" exposure at this ISO
    bool ladder = false;  // White: part of the 1-stop linearity ladder
};

std::string fmtShutter(int64_t ns) {
    char b[32];
    double d = 1e9 / static_cast<double>(ns);
    if (d >= 1) std::snprintf(b, sizeof(b), "1/%.0f s", d);
    else std::snprintf(b, sizeof(b), "%.1f s", ns * 1e-9);
    return b;
}

void calSweepMain() {
    const SensorInfo info = gCamera->sensorInfo();
    int kind;
    std::string base, device;
    {
        std::lock_guard<std::mutex> lk(gCal.mutex);
        kind = gCal.kind;
        base = gCal.base;
        device = gCal.device;
    }
    const double frameNs = 1e9 / gCamera->frameRate();
    const int64_t maxExp = std::min<int64_t>(info.maxExposureNs, static_cast<int64_t>(frameNs * 0.95));
    const int64_t minExp = std::max<int64_t>(info.minExposureNs, 1000);
    std::vector<int> isos;
    for (double iso = info.minIso; iso < info.maxIso * 0.98; iso *= 2.0) isos.push_back(static_cast<int>(std::lround(iso)));
    isos.push_back(info.maxIso);
    std::string error;
    std::vector<std::string> warnings;
    auto setStage = [](const std::string& t) {
        std::lock_guard<std::mutex> lk(gCal.mutex);
        gCal.stage = t;
    };
    auto valid = [&](int64_t t) { return t >= minExp && t <= maxExp; };

    // Plan the steps.
    std::vector<CalStep> steps;
    int ladderIso = 0;
    int64_t halfNs = 0;
    if (kind == 0) {
        for (int iso : isos) {
            steps.push_back({iso, maxExp, 0, false});
            if (valid(1000000) && maxExp > 2000000) steps.push_back({iso, 1000000, 0, false});
        }
    } else {
        // Meter: green in the centre at ~half of the raw range, at the base ISO.
        {
            std::lock_guard<std::mutex> lk(gStateMutex);
            ladderIso = gNativeBaseIso >= info.minIso && gNativeBaseIso <= info.maxIso ? gNativeBaseIso : info.minIso;
        }
        setStage("Metering");
        int64_t t = std::clamp<int64_t>(2000000, minExp, maxExp);
        double level = 0;
        for (int i = 0; i < 10 && error.empty(); ++i) {
            std::vector<CapturedFrame> fr;
            if (!calCollect(t, ladderIso, 1, fr)) {
                error = gCal.cancel ? "cancelled" : "camera did not apply the exposure";
                break;
            }
            const CapturedFrame& c = fr[0];
            level = rawPatchMean(c.data.data(), c.width, c.height, c.rowStride, info.cfa, c.meta.blackLevel,
                                 c.meta.whiteLevel, 0.2, 0b0110);
            t = c.meta.exposureNs;
            if (level > 0.85) {
                if (t <= minExp) { error = "Too bright even at the fastest shutter: aim at a less bright area"; break; }
                t = std::max(minExp, t / 8);
            } else if (level < 0.25 && t < maxExp) {
                double want = t * 0.5 / std::max(level, 0.004);
                t = std::min<int64_t>(maxExp, static_cast<int64_t>(std::min(want, t * 64.0)));
            } else {
                break;
            }
        }
        if (error.empty() && level < 0.03)
            error = "Too dark for the white sweep: use daylight (a window or outdoors), not a lamp";
        halfNs = static_cast<int64_t>(t * 0.5 / std::max(level, 1e-3));
        if (error.empty()) {
            if (halfNs > maxExp) warnings.push_back("light too dim for the brightest ladder steps");
            for (int k = 3; k >= -8; --k) {
                int64_t e = static_cast<int64_t>(std::ldexp(static_cast<double>(halfNs), k));
                if (valid(e)) steps.push_back({ladderIso, e, k, true});
            }
            for (int iso : isos) {
                if (iso == ladderIso) continue;
                for (int k : {2, 0, -2, -4, -6}) {
                    int64_t e = static_cast<int64_t>(std::ldexp(static_cast<double>(halfNs) * ladderIso / iso, k));
                    if (valid(e)) steps.push_back({iso, e, k, false});
                }
            }
        }
    }
    if (error.empty() && steps.empty()) error = "no valid steps for this frame rate";

    // Run them: collect step i while step i-1 is analysed.
    std::vector<std::string> stepJson(steps.size());
    std::vector<std::vector<float>> shadingMaps;
    std::vector<int> mapCols, mapRows;
    std::thread worker;
    int done = 0, failed = 0, w = 0, h = 0;
    bool refSaved = false;
    // Dark sweep: this phone's own profile (noise floor per ISO + hot-pixel map).
    std::mutex profileMutex;
    std::vector<ProfileNoisePoint> noisePoints;
    std::vector<std::pair<int32_t, int32_t>> defectsArray;
    const CaptureState refState = [&] {
        std::lock_guard<std::mutex> lk(gStateMutex);
        return captureState(gSettings, device);
    }();
    for (size_t i = 0; i < steps.size() && error.empty(); ++i) {
        const CalStep& st = steps[i];
        setStage("ISO " + std::to_string(st.iso) + " · " + fmtShutter(st.exposureNs));
        std::vector<CapturedFrame> fr;
        if (!calCollect(st.exposureNs, st.iso, kCalBurst, fr)) {
            if (gCal.cancel) { error = "cancelled"; break; }
            ++failed;
            warnings.push_back("ISO " + std::to_string(st.iso) + " " + fmtShutter(st.exposureNs) + ": no frames");
            continue;
        }
        const CaptureMetadata& m = fr[0].meta;
        w = fr[0].width;
        h = fr[0].height;
        if (kind == 0 && i == 0) {
            // Light leak check on the first (lowest ISO, longest) dark step.
            double lvl = rawPatchMean(fr[0].data.data(), fr[0].width, fr[0].height, fr[0].rowStride, info.cfa,
                                      m.blackLevel, m.whiteLevel, 0.5, 0b1111);
            if (lvl > 0.02) {
                error = "Light reaches the sensor: cover the lens completely (phone face down on a dark cloth)";
                break;
            }
        }
        int mapIndex = -1;
        if (!m.shadingMap.empty()) {
            for (size_t k = 0; k < shadingMaps.size() && mapIndex < 0; ++k)
                if (shadingMaps[k] == m.shadingMap) mapIndex = static_cast<int>(k);
            if (mapIndex < 0) {
                shadingMaps.push_back(m.shadingMap);
                mapCols.push_back(m.shadingCols);
                mapRows.push_back(m.shadingRows);
                mapIndex = static_cast<int>(shadingMaps.size()) - 1;
            }
        }
        // One full reference frame: White at the ladder's metered level, Dark at the highest ISO, longest shutter.
        bool ref = !refSaved && (kind == 1 ? (st.ladder && st.stop == 0) : (st.iso == isos.back() && st.exposureNs == maxExp));
        if (ref) {
            refSaved = writeCaptureFiles(base + "_ref", fr[0], refState);
        }
        if (worker.joinable()) worker.join();
        char b[256];
        std::snprintf(b, sizeof(b), "{\"requestedIso\":%d,\"requestedExposureNs\":%lld,\"stop\":%d,\"ladder\":%s,\"shading\":%d,\"ref\":%s,",
                      st.iso, static_cast<long long>(st.exposureNs), st.stop, st.ladder ? "true" : "false", mapIndex,
                      ref ? "true" : "false");
        std::string head = std::string(b) + frameMetaJson(m, info) + ",\"stats\":";
        worker = std::thread([&, i, head, frames = std::move(fr), cfa = info.cfa] {
            SensorStepInput in;
            in.width = frames[0].width;
            in.height = frames[0].height;
            in.rowStride = frames[0].rowStride;
            in.cfa = cfa;
            std::copy(frames[0].meta.blackLevel, frames[0].meta.blackLevel + 4, in.black);
            in.white = frames[0].meta.whiteLevel;
            for (const auto& c : frames) in.frames.push_back(c.data.data());
            SensorStepStats s = analyzeSensorStep(in);
            stepJson[i] = head + sensorStepJson(s) + "}";
            if (kind == 0 && s.valid) {
                float map[4];
                rawToArrayMap(info, in.width, in.height, map);
                std::lock_guard<std::mutex> lk(profileMutex);
                noisePoints.push_back({frames[0].meta.iso, darkNoiseO(s, in.black, in.white), frames[0].meta.noiseO});
                for (const auto& d : s.defects)
                    defectsArray.push_back({static_cast<int32_t>(std::lround(d.x * map[0] + map[2])),
                                            static_cast<int32_t>(std::lround(d.y * map[1] + map[3]))});
            }
            vesperLog(ANDROID_LOG_INFO, "Vesper", "Sensor sweep: ISO %d %.4f ms: mean G %.1f DN, noise G %.2f DN, row %.3f DN, defects %d",
                      frames[0].meta.iso, frames[0].meta.exposureNs * 1e-6, 0.5 * (s.siteMean[1] + s.siteMean[2]),
                      std::sqrt(0.5 * (s.siteTvar[1] + s.siteTvar[2])), std::sqrt(0.5 * (s.rowVar[1] + s.rowVar[2])),
                      s.defectCount);
        });
        ++done;
        gCalProgress = static_cast<float>(i + 1) / steps.size();
    }
    if (worker.joinable()) worker.join();
    applyShutter(); // back to the user's exposure
    if (error.empty() && done < static_cast<int>(steps.size() + 1) / 2) error = "the camera skipped too many steps";

    if (error.empty()) {
        std::string j = "{\"format\":\"vesper-sensor-calibration/1\",\"kind\":\"";
        j += kind == 0 ? "dark" : "white";
        char b[512];
        std::snprintf(b, sizeof(b), "\",\"device\":\"%s\",\"cameraId\":\"%s\",\"date\":\"%s\",\"width\":%d,\"height\":%d,"
                      "\"fps\":%.3f,\"burst\":%d,\"rotation\":%d,\"ladderIso\":%d,\"meteredHalfNs\":%lld,",
                      jsonEscape(device).c_str(), jsonEscape(gCamera->cameraId()).c_str(),
                      localDateTime("%Y-%m-%d %H:%M:%S").c_str(), w, h, gCamera->frameRate(), kCalBurst, refState.rotation,
                      ladderIso, static_cast<long long>(halfNs));
        j += b;
        j += sensorInfoJson(info, w, h) + ",\"warnings\":[";
        for (size_t k = 0; k < warnings.size(); ++k) j += (k ? ",\"" : "\"") + jsonEscape(warnings[k]) + "\"";
        j += "],\"shadingMaps\":[";
        for (size_t k = 0; k < shadingMaps.size(); ++k) {
            std::snprintf(b, sizeof(b), "%s{\"cols\":%d,\"rows\":%d,\"map\":", k ? "," : "", mapCols[k], mapRows[k]);
            j += b;
            j += jsonArray(shadingMaps[k].data(), shadingMaps[k].size()) + "}";
        }
        j += "],\"steps\":[";
        bool first = true;
        for (const auto& sj : stepJson) {
            if (sj.empty()) continue;
            if (!first) j += ',';
            j += sj;
            first = false;
        }
        j += "]}";
        FILE* fp = std::fopen((base + ".json").c_str(), "w");
        if (!fp) {
            error = "could not write the result";
        } else {
            std::fwrite(j.data(), 1, j.size(), fp);
            std::fclose(fp);
            vesperLog(ANDROID_LOG_INFO, "Vesper", "Sensor %s sweep saved: %s.json (%d steps, %d skipped, %zu KB)",
                      kind == 0 ? "dark" : "white", base.c_str(), done, failed, j.size() / 1024);
        }
        if (kind == 0) {
            // The app merges this into the phone's saved profile and applies it.
            std::sort(defectsArray.begin(), defectsArray.end());
            defectsArray.erase(std::unique(defectsArray.begin(), defectsArray.end()), defectsArray.end());
            std::vector<int32_t> xy;
            for (const auto& [x, y] : defectsArray) {
                xy.push_back(x);
                xy.push_back(y);
            }
            std::string pj = sensorProfileJson(device, gCamera->cameraId(), "dark sweep " + localDateTime("%Y-%m-%d %H:%M"),
                                               noisePoints, xy);
            if (FILE* pf = std::fopen((base + "_profile.json").c_str(), "w")) {
                std::fwrite(pj.data(), 1, pj.size(), pf);
                std::fclose(pf);
                vesperLog(ANDROID_LOG_INFO, "Vesper", "Sensor profile from this sweep: %zu noise points, %zu hot pixels",
                          noisePoints.size(), defectsArray.size());
            }
        }
    }
    if (!error.empty()) vesperLog(ANDROID_LOG_WARN, "Vesper", "Sensor sweep failed: %s", error.c_str());
    std::lock_guard<std::mutex> lk(gCal.mutex);
    gCal.error = error;
    gCal.result = error.empty() ? base : "";
    gCal.stage.clear();
    gCalProgress = -1.0f;
}

// Settings page open (not recording): skip all per-frame work but keep the
// camera streaming, so returning is instant and the UI gets the GPU/CPU.
std::atomic<bool> gProcessingPaused{false};

// Gyroflow (0.28.0): called once per take with the first recorded frame. Builds
// the GCSV header fields and the lens profile from this frame's geometry; the
// IMU thread does the file writing.
void gyroflowFirstFrame(const RawFrame& f, int64_t firstTimestampNs, const SensorInfo& info, const Settings& s,
                        const FrameParams& p, int outW, int outH, int rot) {
    const CaptureMetadata& m = *f.meta;
    GcsvHeader h;
    h.vendor = "Vesper Cine " + gGyroTake.appVersion + " / " + gGyroTake.brand + " " + gGyroTake.model;
    h.videoFilename = gGyroTake.videoName;
    std::string override;
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        override = gGyroOrientationOverride;
    }
    const std::string autoOrientation = gcsvOrientation(info.orientation, rot);
    h.orientation = override.empty() ? autoOrientation : override;
    LOGI("Gyroflow: IMU orientation %s (%s; sensor orientation %d, output rotation %d, auto would be %s)", h.orientation.c_str(),
         override.empty() ? "auto" : "developer override", info.orientation, rot, autoOrientation.c_str());
    h.readoutDirection = readoutDirectionFor(rot);
    // t = 0 is the start of exposure of the first video frame (camera SENSOR_TIMESTAMP, converted to
    // BOOTTIME like the sensor events); Gyroflow's sync offset covers the rest.
    h.note = "t=0 is the first video frame (sensor timestamp = start of exposure); OIS should be off";
    h.readoutMs = m.rollingShutterSkewNs * readoutFraction(p.cropRect[3], f.height) * 1e-6;

    std::string lensPath, lensJson;
    const bool rotated = (rot % 180) != 0;
    if (rotated && !s.lensCorrection) {
        LOGW("Gyroflow: no lens profile (distortion terms are not converted for rotation %d with Lens Correction off)", rot);
    } else if (info.hasDistortion && info.intrinsics[0] > 0 && info.intrinsics[1] > 0) {
        LensProfileInput lp;
        lp.brand = gGyroTake.brand;
        lp.model = gGyroTake.model;
        lp.appVersion = gGyroTake.appVersion;
        lp.width = outW;
        lp.height = outH;
        lp.fps = gCamera ? gCamera->frameRate() : 0;
        lp.readoutMs = h.readoutMs;
        lp.cropMode = s.cropMode == 1 ? "4:3 open gate" : "16:9";
        lp.k = outputIntrinsics(info.intrinsics, p.sensorMap, p.cropRect, outW, outH, rot);
        lp.lensCorrected = s.lensCorrection;
        if (!s.lensCorrection) {
            // The clip still has the lens' own distortion: pass the HAL's Brown-Conrady terms on.
            if (outputDistortion(info.distortion, rot, lp.dist)) lp.note = "Lens Correction was off: distortion from the camera HAL";
            else lp.note = "Lens Correction was off; distortion not converted for this rotation";
        } else {
            lp.note = "Lens Correction on: the image is already rectilinear, distortion is zero";
        }
        lensJson = lensProfileJson(lp);
        lensPath = gGyroTake.base + "_lens.json";
    } else {
        LOGW("Gyroflow: this camera reports no lens calibration, no lens profile written");
    }
    gImu.setFirstFrame(firstTimestampNs, h, lensPath, lensJson);
}

void onFrame(const RawFrame& f) {
    if (!gGpu) return;
    // Calibration captures work with Settings open (processing paused) too.
    if (gCalProgress >= 0) feedCalSweep(f);
    {
        std::string calBase, calDevice;
        Settings cs;
        {
            std::lock_guard<std::mutex> lk(gStateMutex);
            calBase.swap(gCalibrationRequest);
            calDevice = gCalibrationDevice;
            cs = gSettings;
        }
        if (!calBase.empty()) {
            // Copy now (~3 ms), write the ~30 MB of files off the camera thread.
            std::thread([base = calBase, frame = copyFrame(f), st = captureState(cs, calDevice)] {
                writeCaptureFiles(base, frame, st);
                std::lock_guard<std::mutex> lk(gStateMutex);
                gCalibrationSaved = base;
            }).detach();
        }
    }
    if (gProcessingPaused && !(gRecorder && gRecorder->isRecording())) {
        // Paused (Settings open): no frames are expected, so restart the drop
        // and viewfinder-pacing measurements instead of counting the pause.
        gLastTimestampNs = 0;
        gGpu->resetPacing();
        return;
    }
    static int frameIndex = 0;
    const SensorInfo& info = gCamera->sensorInfo();
    const CaptureMetadata& meta = *f.meta;

    // Drop detection / fps from sensor timestamps.
    double frameNs = 1e9 / gCamera->frameRate();
    if (gLastTimestampNs > 0) {
        double gap = static_cast<double>(f.timestampNs - gLastTimestampNs);
        if (gap > 1.5 * frameNs) gCameraDrops += static_cast<int64_t>(std::lround(gap / frameNs)) - 1;
        gMeasuredFps = 0.9 * gMeasuredFps + 0.1 * (1e9 / std::max(gap, 1.0));
    }
    gLastTimestampNs = f.timestampNs;
    {
        // Sensor-side drops (frames the camera never delivered), per ~5 s.
        static int64_t lastDrops = 0;
        static int logTick = 0;
        if (++logTick % 120 == 0) {
            int64_t d = gCameraDrops;
            if (d < lastDrops) lastDrops = 0; // counter was reset (Settings opened)
            LOGI("Camera: %.2f fps measured, %lld sensor drops in last 120 frames", gMeasuredFps,
                 static_cast<long long>(d - lastDrops));
            lastDrops = d;
        }
    }
    feedFocus(frameNs * 1e-9);
    if (gSweepProgress >= 0) feedSweep(f);
    if ((++frameIndex & 3) == 0) meterCentre(f);
    if ((frameIndex & 3) == 2) meterFrame(f);
    if ((frameIndex & 3) == 3 && gScopesEnabled) computeScopes(f);

    Settings s;
    NoiseFactors noiseFactor, aiNoiseFactor;
    // Static hot-pixel map in this readout's raw coordinates (camera thread only).
    static std::vector<int32_t> defectsRaw;
    static int defectsVersion = -1, defectsW = 0, defectsH = 0;
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        s = gSettings;
        gRawW = f.width;
        gRawH = f.height;
        noiseFactor = sensorNoiseFactorLocked(meta.iso);
        aiNoiseFactor = aiNoiseFactorLocked(meta.iso);
        if (defectsVersion != gSensorProfile.version || defectsW != f.width || defectsH != f.height) {
            defectsVersion = gSensorProfile.version;
            defectsW = f.width;
            defectsH = f.height;
            float map[4];
            rawToArrayMap(info, f.width, f.height, map);
            std::vector<int32_t> xy;
            // Only an unscaled readout maps photosites 1:1 (true for both Pixel 10 modes).
            if (map[0] == 1.0f && (static_cast<int>(map[3]) & 1) == 0)
                for (size_t i = 0; i + 1 < gSensorProfile.defects.size(); i += 2) {
                    xy.push_back(gSensorProfile.defects[i] - static_cast<int32_t>(map[2]));
                    xy.push_back(gSensorProfile.defects[i + 1] - static_cast<int32_t>(map[3]));
                }
            defectsRaw = prepareDefects(std::move(xy), f.width, f.height);
            if (!gSensorProfile.defects.empty())
                LOGI("Hot-pixel map: %zu of %zu pixels inside this %dx%d readout", defectsRaw.size() / 2,
                     gSensorProfile.defects.size() / 2, f.width, f.height);
        }
    }
    int outW, outH;
    outputSize(s, outW, outH);
    // Freeze the rotation for the length of a recording.
    const bool recNow = gRecorder && gRecorder->isRecording();
    if (!recNow) gRecordingRotation = -1;
    else if (gRecordingRotation < 0) gRecordingRotation = rotationDegrees();
    int rot = recNow ? gRecordingRotation : rotationDegrees();

    FrameInput in;
    FrameParams& p = in.params;
    std::copy(meta.blackLevel, meta.blackLevel + 4, p.blackLevel);
    p.wbGains[0] = s.color.wbGains[0];
    p.wbGains[1] = s.color.wbGains[1];
    p.wbGains[2] = s.color.wbGains[2];
    p.wbGains[3] = meta.whiteLevel;
    p.rawInfo[0] = f.width;
    p.rawInfo[1] = f.height;
    p.rawInfo[2] = f.rowStride;
    p.rawInfo[3] = info.cfa;
    p.quadInfo[0] = f.width / 2;
    p.quadInfo[1] = f.height / 2;
    p.quadInfo[2] = meta.shadingCols;
    p.quadInfo[3] = meta.shadingRows;
    if (!meta.shadingMap.empty()) {
        in.shading = meta.shadingMap.data();
        in.shadingFloats = meta.shadingMap.size();
    }

    // Largest centred crop of the output aspect (measured in unrotated raw space).
    double aspect = (rot == 90 || rot == 270) ? static_cast<double>(outH) / outW : static_cast<double>(outW) / outH;
    double cw = f.width, ch = f.width / aspect;
    if (ch > f.height) { ch = f.height; cw = f.height * aspect; }
    // Raw stream -> pre-correction array: binned readouts scale uniformly;
    // the 16:9 readout is additionally a centred vertical crop of the array.
    const float arrayW = info.preWidth > 0 ? static_cast<float>(info.preWidth) : static_cast<float>(f.width);
    const float arrayH = info.preHeight > 0 ? static_cast<float>(info.preHeight) : static_cast<float>(f.height);
    const float sx = arrayW / f.width;
    p.sensorMap[0] = sx;
    p.sensorMap[1] = sx;
    p.sensorMap[2] = 0.0f;
    p.sensorMap[3] = std::max(0.0f, (arrayH - f.height * sx) * 0.5f);
    p.arrayInfo[0] = arrayW;
    p.arrayInfo[1] = arrayH;

    // Lens distortion: pull the crop in just enough that the corrected frame
    // never samples outside the sensor (barrel correction pushes corners out).
    double shrink = 1.0;
    if (s.lensCorrection && info.hasDistortion) {
        for (; shrink < 1.25; shrink += 0.005) {
            bool inside = true;
            double hw = cw / (2 * shrink), hh = ch / (2 * shrink), cx = f.width * 0.5, cy = f.height * 0.5;
            for (int i = 0; i < 8 && inside; ++i) {
                static const float px[8] = {-1, 0, 1, 1, 1, 0, -1, -1}, py[8] = {-1, -1, -1, 0, 1, 1, 1, 0};
                float x = static_cast<float>(cx + px[i] * hw), y = static_cast<float>(cy + py[i] * hh);
                distortRaw(info, p.sensorMap, x, y);
                inside = x >= 1 && y >= 1 && x <= f.width - 1 && y <= f.height - 1;
            }
            if (inside) break;
        }
        p.lensK[0] = info.distortion[0];
        p.lensK[1] = info.distortion[1];
        p.lensK[2] = info.distortion[2];
        p.lensK[3] = 1.0f;
        p.lensP[0] = info.distortion[3];
        p.lensP[1] = info.distortion[4];
        for (int i = 0; i < 4; ++i) p.lensF[i] = info.intrinsics[i];
    }
    cw /= shrink;
    ch /= shrink;
    p.cropRect[0] = static_cast<float>((f.width - cw) * 0.5);
    p.cropRect[1] = static_cast<float>((f.height - ch) * 0.5);
    p.cropRect[2] = static_cast<float>(cw);
    p.cropRect[3] = static_cast<float>(ch);

    p.flags[3] = s.sharpening | (s.oversampling ? 16 : 0);
    p.noise[0] = s.temporalNr;
    p.noise[1] = s.chromaNr;
    engineNoise(meta, noiseFactor, p.noise[2], p.noise[3]);
    p.cleanFlags[0] = s.hotPixelFix ? 1 : 0;
    p.cleanFlags[1] = s.temporalNr > 0 ? 1 : 0;
    p.cleanFlags[3] = s.nrAlignment ? 1 : 0;

    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        std::copy(p.cropRect, p.cropRect + 4, gGeom.crop);
        std::copy(p.sensorMap, p.sensorMap + 4, gGeom.sensorMap);
        gGeom.rot = rot;
        gGeom.focusDiopters = meta.focusDiopters;
        gGeom.afState = meta.afState;
        gGeom.faceNorm[2] = 0;
        if (meta.face[2] > meta.face[0]) {
            float c[4];
            for (int i = 0; i < 2; ++i) {
                float rx = (meta.face[i * 2] - info.preLeft - p.sensorMap[2]) / sx;
                float ry = (meta.face[i * 2 + 1] - info.preTop - p.sensorMap[3]) / sx;
                cropToOutput(rot, (rx - p.cropRect[0]) / p.cropRect[2], (ry - p.cropRect[1]) / p.cropRect[3], c[i * 2], c[i * 2 + 1]);
            }
            gGeom.faceNorm[0] = std::min(c[0], c[2]);
            gGeom.faceNorm[1] = std::min(c[1], c[3]);
            gGeom.faceNorm[2] = std::fabs(c[2] - c[0]);
            gGeom.faceNorm[3] = std::fabs(c[3] - c[1]);
        }
        // Google AWB: adopt the HAL's neutral point, smoothed so it glides instead of stepping.
        if (s.awbAuto && meta.neutral[0] > 0 && meta.neutral[1] > 0 && meta.neutral[2] > 0) {
            Vec3 n = {meta.neutral[0] / meta.neutral[1], 1.0f, meta.neutral[2] / meta.neutral[1]};
            if (gAwbNeutral[1] == 0) gAwbNeutral = n;
            for (int i = 0; i < 3; ++i) gAwbNeutral[i] += 0.15f * (n[i] - gAwbNeutral[i]);
            if ((frameIndex & 3) == 1) gSettings.color = gColor.fromCameraNeutral(gAwbNeutral);
            s.color = gSettings.color;
            p.wbGains[0] = s.color.wbGains[0];
            p.wbGains[1] = s.color.wbGains[1];
            p.wbGains[2] = s.color.wbGains[2];
        }
    }

    p.outInfo[0] = outW;
    p.outInfo[1] = outH;
    p.outInfo[2] = rot;
    p.outInfo[3] = s.monitoringMode;
    for (int py = 0; py < 2; ++py) {
        for (int px = 0; px < 2; ++px) {
            int site = cfaSite(info.cfa, px, py);
            if (site == 0) { p.cfaOffsets[0] = px + 0.5f; p.cfaOffsets[1] = py + 0.5f; }
            if (site == 3) { p.cfaOffsets[2] = px + 0.5f; p.cfaOffsets[3] = py + 0.5f; }
        }
    }
    float k = 0.18f * std::exp2(s.headroomStops);
    p.exposure[0] = k;
    p.exposure[1] = s.zebra;
    p.exposure[2] = s.peaking;
    p.exposure[3] = std::log2(k / 0.18f);
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) p.camToRec2020[r * 4 + c] = s.color.camToRec2020[r * 3 + c];
        p.camToRec2020[r * 4 + 3] = 0.0f;
    }
    in.raw = f.data;
    in.rawSize = f.size;
    if (s.hotPixelFix && !defectsRaw.empty()) {
        in.defects = defectsRaw.data();
        in.defectCount = defectsRaw.size() / 2;
    }

    const bool recording = gRecorder && gRecorder->isRecording();
    int slot = -1;
    gGpu->setFrameBudgetMs(frameNs * 1e-6);
    in.timestampNs = f.timestampNs;
    engineNoise(meta, aiNoiseFactor, in.aiNoiseS, in.aiNoiseO);
    // With AI noise reduction the frame rendered now is one from two frames ago: its own timestamp.
    int64_t renderedTs = 0;
    bool ok = gGpu->processFrame(in, recording ? &slot : nullptr, &renderedTs);
    if (ok && recording && slot >= 0) {
        // The first frame the recorder ACCEPTS is its PTS 0 (firstVideoNs_): t = 0 of the motion log.
        if (gRecorder->submitVideoFrame(slot, renderedTs) && gImu.waitingForFirstFrame()) {
            try {
                gyroflowFirstFrame(f, renderedTs, info, s, p, outW, outH, rot);
            } catch (...) {
                LOGW("Gyroflow: could not prepare the motion header, no motion file");
                gImu.requestStop();
            }
        }
    }
    if (!ok) ++gCameraDrops;
}

// Which half of the engine failed to start (device check, 0.27.0).
bool gInitCameraOk = false, gInitGpuOk = false;

bool ensureInit() {
    if (!gCamera) gCamera = std::make_unique<CameraEngine>();
    if (!gGpu) gGpu = std::make_unique<VulkanEngine>();
    if (!gRecorder) gRecorder = std::make_unique<Recorder>();
    // Both are tried (no short-circuit) so the device check can say which one failed.
    gInitCameraOk = gCamera->initialize();
    gInitGpuOk = gGpu->initialize();
    return gInitCameraOk && gInitGpuOk;
}

int writeString(const std::string& s, char* out, int32_t maxLen) {
    if (!out || maxLen <= 0 || s.size() + 1 > static_cast<size_t>(maxLen)) return -2;
    std::memcpy(out, s.c_str(), s.size() + 1);
    return static_cast<int>(s.size());
}

std::string jsonEscape(const std::string& in) {
    std::string out;
    for (char c : in) {
        if (c == '"' || c == '\\') out += '\\';
        if (static_cast<unsigned char>(c) >= 0x20) out += c;
    }
    return out;
}

} // namespace

#define EXPORT __attribute__((visibility("default")))

extern "C" {

EXPORT int32_t vesper_init() {
    bool ok = ensureInit();
    vesperLog(ANDROID_LOG_INFO, "Vesper", "vesper_init: %d", ok);
    return ok ? 0 : -1;
}

EXPORT int32_t vesper_enumerate_cameras(char* out, int32_t maxLen) {
    if (!gCamera) return -1;
    std::string json = "[";
    auto devices = gCamera->enumerateCameras();
    for (size_t i = 0; i < devices.size(); ++i) {
        const auto& d = devices[i];
        char buf[512];
        std::snprintf(buf, sizeof(buf),
                      "{\"id\":\"%s\",\"facing\":%d,\"hwLevel\":%d,\"supportsRaw10\":%s,\"rawWidth\":%d,\"rawHeight\":%d,\"maxFps\":%.2f,"
                      "\"manualSensor\":%s,\"rawCapability\":%s,\"raw16\":%s,\"tsRealtime\":%s,\"modes\":[",
                      jsonEscape(d.id).c_str(), d.facing, d.hardwareLevel, d.supportsRaw10 ? "true" : "false",
                      d.largestRaw.width, d.largestRaw.height, d.largestRaw.maxFps(), d.manualSensor ? "true" : "false",
                      d.rawCapability ? "true" : "false", d.supportsRaw16 ? "true" : "false", d.timestampRealtime ? "true" : "false");
        json += buf;
        for (size_t k = 0; k < d.rawModes.size(); ++k) {
            std::snprintf(buf, sizeof(buf), "%s{\"w\":%d,\"h\":%d,\"maxFps\":%.2f}", k ? "," : "", d.rawModes[k].width,
                          d.rawModes[k].height, d.rawModes[k].maxFps());
            json += buf;
        }
        json += "]}";
        if (i + 1 < devices.size()) json += ",";
    }
    json += "]";
    return writeString(json, out, maxLen);
}

// Device check: what the GPU side of the engine offers (works after a failed init too).
// {"cameraOk":..,"vulkanOk":..,"device":"..","fp16":..,"hqFormat":"R16F|RGBA16F|none"}
EXPORT int32_t vesper_get_gpu_info(char* out, int32_t maxLen) {
    char buf[384];
    const bool ok = gGpu && gInitGpuOk;
    std::snprintf(buf, sizeof(buf), "{\"cameraOk\":%s,\"vulkanOk\":%s,\"device\":\"%s\",\"fp16\":%s,\"hqFormat\":\"%s\"}",
                  gInitCameraOk ? "true" : "false", ok ? "true" : "false", ok ? jsonEscape(gGpu->deviceName()).c_str() : "",
                  ok && gGpu->float16Arithmetic() ? "true" : "false", ok ? gGpu->hqFormatName() : "none");
    return writeString(buf, out, maxLen);
}

EXPORT int32_t vesper_open_camera(const char* id) {
    if (!gCamera || !id) return -1;
    if (!gCamera->openCamera(id)) return -1;
    const DngCalibration cal = withProfile(gCamera->sensorInfo().calibration);
    std::lock_guard<std::mutex> lk(gStateMutex);
    gColor.setCalibration(cal);
    gColor.setClipLinear(0.18f * std::exp2(gSettings.headroomStops));
    setColorLocked(gColor.fromKelvinTint(gSettings.color.kelvin, gSettings.color.tint));
    gHaveCentreSample = false;
    gLastTimestampNs = 0;
    gCameraDrops = 0;
    return 0;
}

// Streams the sensor's largest RAW10 mode — on Pixel that is the 2x2-binned
// readout (e.g. 4080x3072), which is the right choice for video: full field
// of view, best SNR per output pixel, fastest readout (least rolling shutter).
} // extern "C"

namespace {

// Picks the RAW10 mode for the crop and frame rate: matching aspect first
// (the 16:9 binned readout is faster than 4:3 — 60 fps on Pixel 10), then any
// mode fast enough, then the largest. All Pixel modes cover the full width.
RawMode pickMode(int cropMode, double fps) {
    const auto& modes = gCamera->sensorInfo().rawModes; // largest first
    const double want = cropMode == 1 ? 4.0 / 3.0 : 16.0 / 9.0;
    const RawMode* best = nullptr;
    auto score = [&](const RawMode& m) {
        double aspect = static_cast<double>(m.width) / m.height;
        bool fast = m.maxFps() + 0.5 >= fps;
        bool aspectOk = std::fabs(aspect - want) < 0.05 || (cropMode == 0 && aspect < want); // 4:3 can be cropped to 16:9
        // "Full width": near the widest mode, or already wide enough for the 1080p quad image (3840 px).
        bool fullWidth = m.width >= modes.front().width * 0.9 || m.width >= 3840;
        return (fast ? 8 : 0) + (fullWidth ? 4 : 0) + (std::fabs(aspect - want) < 0.05 ? 2 : 0) + (aspectOk ? 1 : 0);
    };
    // Equal scores: the smaller readout (a 50 MP full-resolution mode would cost memcpy time for nothing).
    for (const auto& m : modes) {
        if (!best || score(m) > score(*best) ||
            (score(m) == score(*best) && static_cast<int64_t>(m.width) * m.height < static_cast<int64_t>(best->width) * best->height))
            best = &m;
    }
    return best ? *best : RawMode{};
}

// (Re)starts the capture stream if the chosen RAW mode changed.
int32_t restartStreamIfNeeded(bool force) {
    int crop;
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        crop = gSettings.cropMode;
    }
    RawMode mode = pickMode(crop, gCamera->frameRate());
    if (mode.width == 0) return -1;
    if (!force && gCamera->isStreaming() && gCamera->streamWidth() == mode.width && gCamera->streamHeight() == mode.height) return 0;
    gLastTimestampNs = 0;
    bool ok = gCamera->startCapture(mode.width, mode.height, onFrame);
    vesperLog(ANDROID_LOG_INFO, "Vesper", "Stream mode %dx%d (max %.1f fps) for crop %d @ %.3f fps: %d",
                        mode.width, mode.height, mode.maxFps(), crop, gCamera->frameRate(), ok);
    return ok ? 0 : -1;
}

} // namespace

extern "C" {

EXPORT int32_t vesper_start_stream() {
    if (!gCamera) return -1;
    int32_t r = restartStreamIfNeeded(true);
    applyShutter();
    return r;
}

EXPORT int32_t vesper_stop_stream() {
    stopAudioMonitor();
    if (gRecorder) gRecorder->stop("user");
    gImu.requestStop(); // only signals: the video path never waits for the motion file
    if (gCamera) gCamera->stopCapture();
    return 0;
}

// Stops a running ISO sweep and waits for it (it drives the camera).
void stopIsoSweep() {
    {
        std::lock_guard<std::mutex> lk(gSweep.mutex);
        gSweep.cancel = true;
        gSweep.cv.notify_all();
    }
    if (gSweepThread.joinable()) gSweepThread.join();
}

// Same for a sensor calibration sweep.
void stopCalSweep() {
    {
        std::lock_guard<std::mutex> lk(gCal.mutex);
        gCal.cancel = true;
        gCal.cv.notify_all();
    }
    if (gCalThread.joinable()) gCalThread.join();
}

EXPORT void vesper_close_camera() {
    stopAudioMonitor();
    stopIsoSweep();
    stopCalSweep();
    if (gRecorder) gRecorder->stop("user");
    gImu.requestStop(); // only signals: the video path never waits for the motion file
    if (gCamera) gCamera->closeCamera();
}

EXPORT void vesper_set_frame_rate(double fps) {
    if (!gCamera) return;
    gCamera->setFrameRate(fps);
    if (gCamera->isStreaming()) restartStreamIfNeeded(false);
    applyShutter();
}

// Shutter as an angle: exposure follows the frame rate.
EXPORT void vesper_set_shutter_angle(double angle, int32_t iso) {
    if (!gCamera) return;
    cancelExposureRamp(); // a manual setting wins over a running AE glide
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        gSettings.shutterAngle = std::clamp(angle, 0.1, 360.0);
        gSettings.fixedExposureNs = 0;
        gSettings.iso = iso;
    }
    applyShutter();
}

// Shutter as a speed (exposure time in ns), independent of frame rate.
// The camera clamps it to [sensor minimum, frame duration].
EXPORT void vesper_set_exposure_time(int64_t exposureNs, int32_t iso) {
    if (!gCamera) return;
    cancelExposureRamp(); // a manual setting wins over a running AE glide
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        gSettings.fixedExposureNs = std::max<int64_t>(exposureNs, 1);
        gSettings.iso = iso;
    }
    applyShutter();
}

// {"minExposureNs":..,"maxExposureNs":..,"minIso":..,"maxIso":..,"minFocus":..,"modes":[{"w":..,"h":..,"maxFps":..}]}
EXPORT int32_t vesper_get_capabilities(char* out, int32_t maxLen) {
    if (!gCamera) return -1;
    const SensorInfo& s = gCamera->sensorInfo();
    char buf[256];
    std::snprintf(buf, sizeof(buf), "{\"minExposureNs\":%lld,\"maxExposureNs\":%lld,\"minIso\":%d,\"maxIso\":%d,\"maxAnalogIso\":%d,\"minFocus\":%.3f,\"modes\":[",
                  static_cast<long long>(s.minExposureNs), static_cast<long long>(s.maxExposureNs), s.minIso, s.maxIso, s.maxAnalogIso, s.minFocusDiopters);
    std::string json = buf;
    for (size_t i = 0; i < s.rawModes.size(); ++i) {
        std::snprintf(buf, sizeof(buf), "%s{\"w\":%d,\"h\":%d,\"maxFps\":%.2f}", i ? "," : "",
                      s.rawModes[i].width, s.rawModes[i].height, s.rawModes[i].maxFps());
        json += buf;
    }
    json += "]}";
    return writeString(json, out, maxLen);
}

// One-shot auto-exposure assist from the latest whole-frame raw statistics.
// Places the scene's log-average at 18% grey *unless* that would clip more
// than 0.5% of the frame — highlights win. priority 2 = cleanest (native ISO, shutter to 180 deg, then gain); 0 = keep the shutter
// (move ISO first, cinema-style), 1 = keep ISO (move the shutter first).
// Writes the new exposure/ISO; returns 0, or -1 if no statistics yet.
// Call repeatedly for a converging result on very over/under-exposed scenes.
EXPORT int32_t vesper_auto_expose(int32_t priority, int64_t* outExposureNs, int32_t* outIso) {
    if (!gCamera) return -1;
    MeterStats m;
    float headroom;
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        m = gMeter;
        headroom = gSettings.headroomStops;
    }
    if (!m.valid || m.exposureNs <= 0 || m.iso <= 0) return -1;
    const SensorInfo& info = gCamera->sensorInfo();

    const double greyRaw = std::exp2(-headroom);          // raw green level that encodes as 18% grey
    double scale;
    if (m.faceValid) {
        // Face priority: skin half a stop over 18% grey — a middle ground that
        // keeps light skin out of the shoulder and dark skin out of the noise.
        scale = greyRaw * std::sqrt(2.0) / std::exp(m.faceLogMeanG);
    } else {
        scale = greyRaw / std::exp(m.logMeanG);
    }
    // Highlight protection. A spot reading is a deliberate choice, so the
    // rest of the frame may clip; centre/face metering keeps <0.5% clipped.
    if (!m.spot) {
        if (m.p995 >= 0.98) scale = std::min(scale, 0.35); // clipped: true level unknown, step down ~1.5 stops
        else scale = std::min(scale, 0.92 / std::max(m.p995, 1e-3));
    }
    scale = std::clamp(scale, 1.0 / 64, 64.0);

    const double frameNs = 1e9 / gCamera->frameRate();
    // Never into digital gain: it adds no information to the raw, just clips sooner.
    const int32_t isoCap = std::min(info.maxIso, info.maxAnalogIso > 0 ? info.maxAnalogIso : 3200);
    double t = static_cast<double>(m.exposureNs), iso = m.iso;
    const double target = t * iso * scale;
    auto clampT = [&](double v) { return std::clamp(v, static_cast<double>(info.minExposureNs), std::min(frameNs, static_cast<double>(info.maxExposureNs))); };
    auto clampIso = [&](double v) { return std::clamp(v, static_cast<double>(info.minIso), static_cast<double>(isoCap)); };
    if (priority == 2) {
        // Cleanest image: native ISO first, shutter up to 180 degrees, then gain.
        int base, hcg;
        {
            std::lock_guard<std::mutex> lk(gStateMutex);
            base = gNativeBaseIso;
            hcg = gNativeHcgIso;
        }
        const double maxT = std::min(frameNs * 0.5, static_cast<double>(info.maxExposureNs));
        ExposureChoice c = solveCleanExposure(target, static_cast<double>(info.minExposureNs), maxT, info.minIso, isoCap, base, hcg);
        t = c.exposureNs;
        iso = c.iso;
    } else if (priority == 0) {
        iso = clampIso(target / t);
        t = clampT(target / iso);
    } else {
        t = clampT(target / iso);
        iso = clampIso(target / t);
    }
    int64_t ns = static_cast<int64_t>(t);
    int32_t isoI = static_cast<int32_t>(std::lround(iso));
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        gMeter.valid = false; // wait for a frame at the new exposure before metering again
    }
    // Refinement passes that land within ~1/6 stop leave the exposure alone
    // (no visible nudges) and report the exposure actually in use.
    const double stops = std::log2(static_cast<double>(ns) * isoI / (static_cast<double>(m.exposureNs) * m.iso));
    if (std::fabs(stops) < 0.17) {
        if (outExposureNs) *outExposureNs = m.exposureNs;
        if (outIso) *outIso = m.iso;
        return 0;
    }
    // Glide from the current exposure to the new one (see ExposureRamp).
    ensureFocusThread();
    {
        std::lock_guard<std::mutex> lk(gFocusMutex);
        gExpRampFinalNs = ns;
        gExpRampFinalIso = isoI;
        gExpRampFixed = priority != 0 || std::llabs(ns - m.exposureNs) > m.exposureNs / 50;
        gExpRamp.start(static_cast<double>(m.exposureNs), m.iso, static_cast<double>(ns), isoI);
        gExposureRamping = true;
    }
    if (outExposureNs) *outExposureNs = ns;
    if (outIso) *outIso = isoI;
    vesperLog(ANDROID_LOG_INFO, "Vesper", "Auto-expose (%s): meanG=%.4f p99.5=%.3f x%.3f -> %.3fms ISO %d",
                        m.spot ? "spot" : (m.faceValid ? "face" : "centre"),
                        std::exp(m.faceValid ? m.faceLogMeanG : m.logMeanG), m.p995, scale, ns / 1e6, isoI);
    return 0;
}

EXPORT void vesper_set_kelvin_tint(int32_t kelvin, int32_t tint) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gSettings.awbAuto = false;
    setColorLocked(gColor.fromKelvinTint(kelvin, tint));
}

// Native ISO analysis: dark-frame sweep over the ISO range (lens covered, ~15 s).
// Writes the result JSON to outPath; progress / result / error via status.
EXPORT int32_t vesper_iso_sweep_start(const char* outPath, const char* deviceModel) {
    if (!gCamera || !outPath || gSweepProgress >= 0 || gCalProgress >= 0) return -1;
    if (gSweepThread.joinable()) gSweepThread.join();
    cancelExposureRamp();
    {
        std::lock_guard<std::mutex> lk(gSweep.mutex);
        gSweep.outPath = outPath;
        gSweep.device = deviceModel ? deviceModel : "";
        gSweep.error.clear();
        gSweep.resultPath.clear();
        gSweep.cancel = false;
    }
    gSweepProgress = 0.0f;
    gSweepThread = std::thread(isoSweepMain);
    return 0;
}

EXPORT void vesper_iso_sweep_cancel() {
    std::lock_guard<std::mutex> lk(gSweep.mutex);
    gSweep.cancel = true;
    gSweep.cv.notify_all();
}

// Sensor calibration sweep (tools/calibration/sensor.py): kind 0 = Dark (lens
// covered), 1 = White (flat field). Writes <basePath>.json and a reference
// frame <basePath>_ref.raw10/.json/.dng; progress / stage / result / error via status.
EXPORT int32_t vesper_sensor_sweep_start(int32_t kind, const char* basePath, const char* deviceModel) {
    if (!gCamera || !basePath || !gCamera->isStreaming() || gCalProgress >= 0 || gSweepProgress >= 0) return -1;
    if (gRecorder && gRecorder->isRecording()) return -1;
    if (gCalThread.joinable()) gCalThread.join();
    cancelExposureRamp();
    {
        std::lock_guard<std::mutex> lk(gCal.mutex);
        gCal.kind = kind == 1 ? 1 : 0;
        gCal.base = basePath;
        gCal.device = deviceModel ? deviceModel : "";
        gCal.error.clear();
        gCal.result.clear();
        gCal.stage.clear();
        gCal.cancel = false;
    }
    gCalProgress = 0.0f;
    gCalThread = std::thread(calSweepMain);
    return 0;
}

EXPORT void vesper_sensor_sweep_cancel() {
    std::lock_guard<std::mutex> lk(gCal.mutex);
    gCal.cancel = true;
    gCal.cv.notify_all();
}

// Pause / resume per-frame processing (viewfinder freezes; recording is never paused).
EXPORT void vesper_set_processing_paused(int32_t paused) {
    // Opening Settings starts the DROP counter afresh (never mid-recording).
    if (paused && !(gRecorder && gRecorder->isRecording())) gCameraDrops = 0;
    gProcessingPaused = paused != 0;
}

// Measured native ISOs for the clean auto-exposure (0 = unknown).
EXPORT void vesper_set_native_isos(int32_t baseIso, int32_t hcgIso) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gNativeBaseIso = std::max(0, baseIso);
    gNativeHcgIso = std::max(0, hcgIso);
}

// false: never auto-pause alignment / HQ / NR when the GPU is over budget.
EXPORT void vesper_set_budget_guard(int32_t enable) {
    if (gGpu) gGpu->setBudgetGuard(enable != 0);
}

// GPU benchmark A/B (developer tool): opt-in optimisation experiments,
// a bit mask of VulkanEngine::kExp* (0 = the proven GPU path).
EXPORT void vesper_set_experiments(int32_t mask) {
    if (gGpu) gGpu->setExperiments(mask);
}

// NPU (Phase 1A/1B): informational chip name from Kotlin Build.SOC_MODEL / HARDWARE.
EXPORT void vesper_npu_set_chip(const char* chip) {
    if (gGpu && chip) gGpu->npuRunner().setChipName(chip);
}

EXPORT int32_t vesper_npu_info(char* out, int32_t maxLen) {
    ensureInit();
    std::string j = gGpu ? gGpu->npuRunner().infoJson(gGpu->npuZeroCopy())
                         : "{\"chip\":\"unknown\",\"litertCompiled\":false,\"modelLoaded\":false,\"usingStandIn\":true,\"accelerator\":\"none\",\"zeroCopy\":false,\"lastLatencyMs\":0.0,\"completedFrames\":0,\"lateFrames\":0,\"probeRunning\":false}";
    return writeString(j.c_str(), out, maxLen);
}

// Starts the 100x NPU Probe asynchronously on a dedicated thread.
// Uses fixed quad shapes matching the app's crop mode:
//   cropMode 0 (16:9): [1, 1128, 2000, 4]
//   cropMode 1 (4:3):  [1, 1504, 2000, 4]
// Returns 1 if started, 0 if already running or engine unavailable.
EXPORT int32_t vesper_npu_probe_start(const char* modelPath, int32_t runs, int32_t cropMode) {
    ensureInit();
    if (!gGpu) return 0;
    auto& npu = gGpu->npuRunner();
    if (npu.probeRunning()) return 0;
    const int width = 2000;
    const int height = (cropMode == 1) ? 1504 : 1128;
    const int channels = std::max(4, gGpu->npuChannels());
    const size_t elems = static_cast<size_t>(width) * height * channels;
    // Synthetic deterministic fp16 quad-like ramp (0x3400 ~= 0.25 in IEEE fp16)
    // so the probe works identically whether or not streaming is active.
    std::vector<uint16_t> input(elems, 0x3400u);
    npu.startProbe(modelPath ? modelPath : "", std::move(input), width, height, channels, runs > 0 ? runs : 100);
    return 1;
}

EXPORT int32_t vesper_npu_probe_result(char* out, int32_t maxLen) {
    if (!gGpu) return writeString("{\"ok\":false,\"running\":false,\"error\":\"engine unavailable\"}", out, maxLen);
    auto& npu = gGpu->npuRunner();
    if (npu.probeRunning()) return writeString("{\"running\":true}", out, maxLen);
    std::string j = npu.probeReport().toJson();
    return writeString(j.c_str(), out, maxLen);
}

// GPU benchmark (developer tool): motion search every n-th frame, 0 = automatic.
EXPORT void vesper_set_align_interval(int32_t n) {
    if (gGpu) gGpu->setAlignInterval(n);
}

// GPU benchmark pass-cost probe (developer tool): run one pass (or part of
// one) an extra time per frame; see VulkanEngine::setRepeatPass.
EXPORT void vesper_set_repeat_pass(int32_t pass) {
    if (gGpu) gGpu->setRepeatPass(pass);
}

// HQ oversampling: luma rebuilt from the full-resolution sensor and
// area-downsampled to the output (sharper, less moire); off = quad-only path.
EXPORT void vesper_set_oversampling(int32_t enable) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gSettings.oversampling = enable != 0;
}

// Detail enhancement: 0 off, 1 low, 2 medium, 3 high (noise-aware unsharp mask,
// applied to recording and viewfinder).
// In-app log (developer "App log" screen). Writes the buffered lines, oldest
// first, newline-separated; returns the length, or -(needed bytes) if maxLen
// is too small.
EXPORT int32_t vesper_get_log(char* out, int32_t maxLen) {
    auto& log = vesper::appLog();
    std::string text;
    {
        std::lock_guard<std::mutex> lk(log.mutex);
        if (log.dropped) text += "... " + std::to_string(log.dropped) + " older lines dropped\n";
        for (const auto& l : log.lines) { text += l; text += '\n'; }
    }
    if (!out || text.size() + 1 > static_cast<size_t>(maxLen)) return -static_cast<int32_t>(text.size() + 1);
    std::memcpy(out, text.c_str(), text.size() + 1);
    return static_cast<int32_t>(text.size());
}

EXPORT void vesper_clear_log() {
    auto& log = vesper::appLog();
    std::lock_guard<std::mutex> lk(log.mutex);
    log.lines.clear();
    log.dropped = 0;
}

// Lets the Dart side add its own lines (benchmark results, UI events).
EXPORT void vesper_log_line(const char* tag, const char* message) {
    vesperLog(ANDROID_LOG_INFO, tag ? tag : "Vesper_UI", "%s", message ? message : "");
}

// Recording power saver: 1 = stop updating the viewfinder (recording unaffected).
EXPORT void vesper_set_viewfinder_paused(int32_t paused) {
    if (gGpu) gGpu->setViewfinderPaused(paused != 0);
}

EXPORT void vesper_set_viewfinder_zoom(float cx, float cy, float scale) {
    if (gGpu) gGpu->setViewfinderZoom(cx, cy, scale);
}

EXPORT void vesper_set_sharpening(int32_t level) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gSettings.sharpening = std::clamp(level, 0, 3);
}

// Histogram / waveform overlay: computed only while enabled (~6 Hz at 24 fps).
EXPORT void vesper_set_scopes(int32_t enable) {
    gScopesEnabled = enable != 0;
    if (!enable) {
        std::lock_guard<std::mutex> lk(gScopeMutex);
        gScopesValid = false;
    }
}

// Copies the latest scopes: hist[64] (0..1 of the tallest bin) and
// wave[128 columns x 64 bins] (column-major, fraction of that column's
// samples; bin 0 = code value 0). Returns 0, or -1 if none yet.
EXPORT int32_t vesper_get_scopes(float* hist, float* wave) {
    std::lock_guard<std::mutex> lk(gScopeMutex);
    if (!gScopesValid) return -1;
    if (hist) std::copy(gHist, gHist + kHistBins, hist);
    if (wave) std::copy(gWave, gWave + kWaveCols * kWaveBins, wave);
    return 0;
}

// Eyedropper: sample white balance at an output-normalised point from the next
// frames. Poll vesper_lock_white_balance until it stops returning -1.
EXPORT void vesper_pick_white_balance(float ox, float oy) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gWbPoint[0] = std::clamp(ox, 0.0f, 1.0f);
    gWbPoint[1] = std::clamp(oy, 0.0f, 1.0f);
    gHaveCentreSample = false;
}

// One-shot white balance off the raw eyedropper patch (centre by default). Writes the equivalent
// Kelvin/tint back so the UI dial can follow. Returns 0 on success.
EXPORT int32_t vesper_lock_white_balance(double* outKelvin, double* outTint) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    if (!gHaveCentreSample) return -1;
    Vec3 n = gCentreRaw;
    if (n[0] < 0.005f || n[1] < 0.005f || n[2] < 0.005f) return -2; // too dark to trust
    ColorState c = gColor.fromCameraNeutral(n);
    gSettings.awbAuto = false;
    setColorLocked(c);
    if (outKelvin) *outKelvin = c.kelvin;
    if (outTint) *outTint = c.tint;
    vesperLog(ANDROID_LOG_INFO, "Vesper", "WB lock: raw neutral %.4f %.4f %.4f -> %.0fK tint %.1f, gains R%.3f B%.3f",
                        n[0], n[1], n[2], c.kelvin, c.tint, c.wbGains[0], c.wbGains[2]);
    return 0;
}

// White balance source: 1 = Google's AWB (HAL neutral point, continuously
// followed), 0 = manual. Switching to manual keeps the current K/tint.
EXPORT void vesper_set_auto_white_balance(int32_t enable) {
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        gSettings.awbAuto = enable != 0;
        gAwbNeutral = {0, 0, 0};
    }
    if (gCamera) gCamera->setAutoWhiteBalance(enable != 0);
}

// 0 = manual (vesper_set_focus), 1 = continuous AF (PDAF + laser, via the HAL).
// Switching from continuous to manual locks the lens where AF left it.
EXPORT void vesper_set_focus_mode(int32_t mode) {
    {
        std::lock_guard<std::mutex> lk(gFocusMutex);
        gFocus.cancel();
        gFocusLocked = mode != 1;
    }
    if (gCamera) gCamera->setFocusMode(mode == 1 ? FocusMode::Continuous : FocusMode::Manual);
}

// Tap-to-focus at an output-normalised point (0..1, upright viewfinder), using
// the HAL's PDAF + laser AF. lock = 0: track the region (CONTINUOUS_PICTURE,
// scan restarted now); lock = 1: one PDAF scan, then the HAL holds focus.
EXPORT void vesper_focus_at(float ox, float oy, int32_t lock) {
    if (!gCamera) return;
    {
        std::lock_guard<std::mutex> lk(gFocusMutex);
        gFocus.cancel();
        gFocusLocked = lock != 0;
    }
    FrameGeometry g;
    bool lensCorrection;
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        g = gGeom;
        lensCorrection = gSettings.lensCorrection;
    }
    const SensorInfo& info = gCamera->sensorInfo();
    float u, v;
    outputToCrop(g.rot, std::clamp(ox, 0.0f, 1.0f), std::clamp(oy, 0.0f, 1.0f), u, v);
    float rx = g.crop[0] + u * g.crop[2], ry = g.crop[1] + v * g.crop[3];
    // The viewfinder is lens-corrected: find the raw pixel the tapped point came from.
    if (lensCorrection && info.hasDistortion) distortRaw(info, g.sensorMap, rx, ry);
    float ax = rx * g.sensorMap[0] + g.sensorMap[2];
    float ay = ry * g.sensorMap[1] + g.sensorMap[3];
    float nx = ax / std::max(1, info.preWidth), ny = ay / std::max(1, info.preHeight);
    // ~8% of the frame width, square on the sensor.
    const float hw = 0.04f, hh = 0.04f * info.preWidth / std::max(1, info.preHeight);
    gCamera->setFocusRegion(nx - hw, ny - hh, 2 * hw, 2 * hh);
    gCamera->setFocusMode(lock ? FocusMode::Single : FocusMode::Continuous);
    gCamera->triggerAutofocus();
}

EXPORT void vesper_set_focus_point(float ox, float oy) { vesper_focus_at(ox, oy, 0); }

EXPORT void vesper_clear_focus_point() {
    if (gCamera) gCamera->setFocusRegion(0, 0, 0, 0);
}

// Smooth rack to a manual focus distance (diopters).
EXPORT void vesper_focus_pull_to(float diopters) {
    if (!gCamera) return;
    ensureFocusThread();
    double current;
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        current = diopterToP(gGeom.focusDiopters);
    }
    std::lock_guard<std::mutex> lk(gFocusMutex);
    gFocusLocked = false;
    gFocus.pullTo(current, diopterToP(diopters));
}

// Seconds for a full-range focus move (cinema pulls ~1-2 s).
EXPORT void vesper_set_focus_speed(float fullRangeSeconds) {
    std::lock_guard<std::mutex> lk(gFocusMutex);
    gFocus.setSpeed(fullRangeSeconds);
}

// Stops any smooth pull and holds the lens where it is; used after hardware
// AF converges to lock it ("AF-L").
EXPORT void vesper_focus_lock() {
    {
        std::lock_guard<std::mutex> lk(gFocusMutex);
        gFocus.cancel();
        gFocusLocked = true;
    }
    if (gCamera) gCamera->setFocusMode(FocusMode::Manual);
}

// Metering: mode 0 = centre-weighted with face priority, 1 = spot at (x, y) (output-normalised).
EXPORT void vesper_set_metering(int32_t mode, float x, float y) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gSettings.meterMode = mode == 1 ? 1 : 0;
    gSettings.meterX = std::clamp(x, 0.0f, 1.0f);
    gSettings.meterY = std::clamp(y, 0.0f, 1.0f);
    gMeter.valid = false; // next auto-expose waits for fresh statistics
}

EXPORT void vesper_set_face_detection(int32_t enable) {
    if (gCamera) gCamera->setFaceDetection(enable != 0);
}

// Image processing toggles (all applied on the GPU, all optional).
EXPORT void vesper_set_lens_correction(int32_t enable) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gSettings.lensCorrection = enable != 0;
}
EXPORT void vesper_set_hot_pixel_fix(int32_t enable) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gSettings.hotPixelFix = enable != 0;
}
// 0 = off; typical 0.5 (low) .. 0.85 (high): max weight given to the previous frame.
EXPORT void vesper_set_temporal_nr(float strength) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gSettings.temporalNr = std::clamp(strength, 0.0f, 0.9f);
}
// Tile alignment for temporal NR (HDR+-style motion field): keeps denoising
// through handheld shake and pans instead of rejecting moving tiles.
EXPORT void vesper_set_nr_alignment(int32_t enable) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gSettings.nrAlignment = enable != 0;
}
// 0 = off .. 1 = full chroma smoothing (luma/detail untouched).
EXPORT void vesper_set_chroma_nr(float strength) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gSettings.chromaNr = std::clamp(strength, 0.0f, 1.0f);
}

// Asks the camera thread to save the next raw frame + metadata to
// `<basePath>.raw10` / `<basePath>.json` for tools/calibration.
EXPORT void vesper_capture_calibration_frame(const char* basePath, const char* deviceModel) {
    if (!basePath) return;
    std::lock_guard<std::mutex> lk(gStateMutex);
    gCalibrationRequest = basePath;
    gCalibrationDevice = deviceModel ? deviceModel : "";
}

// Per-device chart calibration: `count` (1 or 2) forward matrices, 9 floats
// each row-major, with their CCTs. count = 0 clears it (factory calibration).
EXPORT void vesper_set_color_profile(int32_t count, const float* matrices, const float* kelvins) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gProfile.count = std::clamp(count, 0, 2);
    for (int i = 0; i < gProfile.count; ++i) {
        std::copy(matrices + 9 * i, matrices + 9 * i + 9, gProfile.fm[i].begin());
        gProfile.kelvin[i] = kelvins[i];
    }
    if (gCamera) {
        gColor.setCalibration(withProfile(gCamera->sensorInfo().calibration));
        setColorLocked(gColor.fromKelvinTint(gSettings.color.kelvin, gSettings.color.tint));
    }
}

// Per-device sensor profile (assets/sensor_profiles/*.json, written by
// tools/calibration/sensor.py --profile): dark-noise (O) correction factors at
// `nIso` ISOs, and `nDefects` hot pixels as (x, y) in pre-correction array
// coordinates. Zero counts clear.
EXPORT void vesper_set_sensor_profile(int32_t nIso, const float* isos, const float* factors, int32_t nDefects,
                                      const int32_t* xy) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    SensorProfile& p = gSensorProfile;
    p.isos.assign(isos, isos + std::max(nIso, 0));
    p.noiseFactors.assign(factors, factors + std::max(nIso, 0));
    for (float& f : p.noiseFactors) f = std::clamp(f, 0.25f, 8.0f);
    p.defects.assign(xy, xy + 2 * std::max(nDefects, 0));
    ++p.version;
    float lo = 1, hi = 1;
    if (!p.noiseFactors.empty()) {
        lo = *std::min_element(p.noiseFactors.begin(), p.noiseFactors.end());
        hi = *std::max_element(p.noiseFactors.begin(), p.noiseFactors.end());
    }
    LOGI("Sensor profile: dark-noise correction at %d ISOs (x%.2f..x%.2f), %d hot pixels mapped", nIso, lo, hi, nDefects);
}

// Shot-noise (S) correction of the same profile: measured / HAL S at `n` ISOs
// (from White sweeps, tools/calibration/sensor.py). n = 0 clears.
// AI noise reduction (0.34.0): the shot-noise table, sent whatever NR Character is set.
EXPORT void vesper_set_ai_shot_noise_profile(int32_t n, const float* isos, const float* factors) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    SensorProfile& p = gSensorProfile;
    p.aiShotIsos.assign(isos, isos + std::max(n, 0));
    p.aiShotFactors.assign(factors, factors + std::max(n, 0));
    for (float& f : p.aiShotFactors) f = std::clamp(f, 0.25f, 8.0f);
}

EXPORT void vesper_set_shot_noise_profile(int32_t n, const float* isos, const float* factors) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    SensorProfile& p = gSensorProfile;
    p.shotIsos.assign(isos, isos + std::max(n, 0));
    p.shotFactors.assign(factors, factors + std::max(n, 0));
    for (float& f : p.shotFactors) f = std::clamp(f, 0.25f, 8.0f);
    float lo = 1, hi = 1;
    if (!p.shotFactors.empty()) {
        lo = *std::min_element(p.shotFactors.begin(), p.shotFactors.end());
        hi = *std::max_element(p.shotFactors.begin(), p.shotFactors.end());
    }
    LOGI("Sensor profile: shot-noise correction at %d ISOs (x%.2f..x%.2f)", n, lo, hi);
}

// Switch between the chart profile (if loaded) and the factory calibration.
EXPORT void vesper_use_color_profile(int32_t enable) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gProfileEnabled = enable != 0;
    if (gCamera) {
        gColor.setCalibration(withProfile(gCamera->sensorInfo().calibration));
        setColorLocked(gColor.fromKelvinTint(gSettings.color.kelvin, gSettings.color.tint));
    }
}

EXPORT void vesper_set_ois(int32_t enable) { if (gCamera) gCamera->setOpticalStabilization(enable != 0); }
EXPORT void vesper_set_focus(float diopters) { if (gCamera) gCamera->setFocusDistance(diopters); }
EXPORT float vesper_get_min_focus() { return gCamera ? gCamera->sensorInfo().minFocusDiopters : 0.0f; }

EXPORT void vesper_set_crop_mode(int32_t mode) {
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        gSettings.cropMode = mode == 1 ? 1 : 0;
    }
    if (gCamera && gCamera->isStreaming()) {
        restartStreamIfNeeded(false);
        applyShutter();
    }
}

EXPORT void vesper_set_resolution(int32_t resolution) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gSettings.resolution = resolution == 1 ? 1 : 0;
}

EXPORT void vesper_get_output_size(int32_t* w, int32_t* h) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    int ow, oh;
    outputSize(gSettings, ow, oh);
    if (w) *w = ow;
    if (h) *h = oh;
}

EXPORT void vesper_set_monitoring_mode(int32_t mode) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gSettings.monitoringMode = std::clamp(mode, 0, 4);
}

EXPORT void vesper_set_zebra_threshold(float t) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gSettings.zebra = std::clamp(t, 0.5f, 1.0f);
}

// Highlight headroom above 18% grey (stops). Sensor clip maps to scene-linear
// 0.18 * 2^stops; 5.5 puts clip at Apple Log ~0.95. See README.
EXPORT void vesper_set_highlight_headroom(float stops) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gSettings.headroomStops = std::clamp(stops, 3.0f, 6.3f);
    gColor.setClipLinear(0.18f * std::exp2(gSettings.headroomStops));
    setColorLocked(gColor.fromKelvinTint(gSettings.color.kelvin, gSettings.color.tint));
}

// Takes ownership of `fd`. codec: 0 = HEVC, 1 = AV1. Returns 0 on success.
EXPORT int32_t vesper_start_recording(int32_t fd, int32_t codec, int32_t audio) {
    if (!gRecorder || !gGpu || !gCamera || !gCamera->isStreaming()) {
        if (fd >= 0) close(fd);
        return -1;
    }
    RecorderConfig cfg;
    cfg.fd = fd;
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        outputSize(gSettings, cfg.width, cfg.height);
    }
    cfg.fps = gCamera->frameRate();
    cfg.codec = codec == 1 ? VideoCodec::Av1 : VideoCodec::Hevc;
    cfg.quality = gRecordQuality.load();
    cfg.audio = audio != 0;
    cfg.audioDeviceId = gAudioDevice.load();
    stopAudioMonitor(); // never two input streams at once; the level poll restarts it after the take
    cfg.timestampRealtime = gCamera->sensorInfo().timestampRealtime;
    std::string error;
    GyroTarget gyro;
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        gyro = gGyroTarget;
        gGyroTarget = GyroTarget{};
    }
    // The logger starts first so it is ready before frame 0 reaches the recorder. It runs on its own
    // thread and reports its own failures: it can never affect the take.
    const bool withGyro = !gyro.base.empty();
    if (withGyro) {
        gGyroTake = gyro;
        ImuTimeBase tb;
        tb.cameraRealtime = cfg.timestampRealtime;
        tb.boottimeMinusMonotonicNs = measureBoottimeMinusMonotonicNs();
        gImu.start(gyro.base + ".gcsv", tb);
    }
    const bool started = gRecorder->start(cfg, gGpu.get(), &error);
    if (!started && withGyro) gImu.requestStop();
    return started ? 0 : -1;
}

// Gyroflow motion data for the NEXT take (0.28.0): `base` = path without
// extension in app storage (<base>.gcsv and <base>_lens.json are written
// there and published by the app afterwards), `videoName` = the mp4's name.
// An empty `base` turns it off. Consumed by vesper_start_recording.
// Developer override of the gcsv IMU orientation ("" or an invalid string = automatic).
EXPORT void vesper_set_gyroflow_orientation(const char* orientation) {
    std::string o = orientation ? orientation : "";
    if (!o.empty() && !validOrientation(o)) o.clear();
    std::lock_guard<std::mutex> lk(gStateMutex);
    gGyroOrientationOverride = o;
}

EXPORT void vesper_set_gyroflow_target(const char* base, const char* videoName, const char* brand, const char* model,
                                       const char* appVersion) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    gGyroTarget.base = base ? base : "";
    gGyroTarget.videoName = videoName ? videoName : "";
    gGyroTarget.brand = brand ? brand : "";
    gGyroTarget.model = model ? model : "";
    gGyroTarget.appVersion = appVersion ? appVersion : "";
}

// Ends the motion log of the take (idempotent; <= ~200 ms). The app calls it
// before publishing the files, also when the recorder stopped by itself.
EXPORT void vesper_gyroflow_finish() {
    gImu.requestStop(); // only signals: the video path never waits for the motion file
}

// Recording Quality: bitrate multiplier for the next take (1 standard, 2 high, 3 max).
EXPORT void vesper_set_recording_quality(double scale) {
    gRecordQuality = std::clamp(scale, 1.0, 4.0);
}

// Microphone for the next take and the level monitor (AudioDeviceInfo id; 0 = the system's choice).
EXPORT void vesper_set_audio_device(int32_t deviceId) {
    gAudioDevice = std::max(0, deviceId);
}

// Levels before a take: the UI turns this on while the meters are shown.
EXPORT void vesper_set_audio_monitor(int32_t enable) {
    gAudioMonitorWanted = enable != 0;
    if (!enable) stopAudioMonitor();
}

// Polled by the UI (~15 Hz). out[0], out[1] = peak dBFS left / right since the last call,
// out[2] = 1 if a sample clipped, out[3] = source: 0 none, 1 level monitor, 2 recording.
// Also starts / stops the preview monitor: on while streaming and not recording.
EXPORT int32_t vesper_get_audio_levels(float* out) {
    const bool recording = gRecorder && gRecorder->isRecording();
    const bool streaming = gCamera && gCamera->isStreaming();
    bool monitoring = false;
    {
        std::lock_guard<std::mutex> lk(gAudioMonitorMutex);
        if (gAudioMonitorWanted && streaming && !recording) {
            // A failed start is retried at most every 2 s (no log flood without permission).
            static int64_t lastTryMs = -10000;
            const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            const bool deviceChanged = gAudioMonitor.running() && gAudioMonitor.deviceId() != gAudioDevice.load();
            if ((!gAudioMonitor.running() || deviceChanged) && nowMs - lastTryMs >= 2000) {
                lastTryMs = nowMs;
                gAudioMonitor.start(gAudioDevice.load());
            }
        } else {
            gAudioMonitor.stop();
        }
        monitoring = gAudioMonitor.running();
    }
    const AudioLevels l = audioMeter().read();
    if (out) {
        out[0] = l.peakDb[0];
        out[1] = l.peakDb[1];
        out[2] = l.clipped ? 1.0f : 0.0f;
        out[3] = recording && (l.active || (gRecorder && gRecorder->status().audio)) ? 2.0f : (monitoring ? 1.0f : 0.0f);
    }
    return 0;
}

EXPORT void vesper_stop_recording() {
    if (gRecorder) gRecorder->stop("user");
    gImu.requestStop(); // only signals: the video path never waits for the motion file
}

// --- Heat ---------------------------------------------------------------------
// Polled once a second from the status call (UI thread: the thermal service is
// a binder call, never made on the camera thread). Android 12+ forecasts the
// "headroom" to the severe level (1.0 = severe) 10 s ahead; older versions
// only report the current status. Mapped to the engine's heat level:
//   3 severe (or worse)                 -> minimal processing, keep recording
//   2 forecast >= 0.9  (or moderate)    -> step one stage down every ~15 s
//   1 forecast >= 0.8  (or light)       -> hold: nothing comes back
//   0 below that (0.75 to leave level 1) -> normal guard
// The recorder stops a take only at "critical" (recorder.cpp).
struct HeatState {
    AThermalManager* mgr = nullptr;
    std::chrono::steady_clock::time_point last{};
    int status = 0;
    float headroom = -1.0f; // -1: no forecast on this device
    int level = 0;
};
HeatState gHeat;

void pollHeat() {
    auto now = std::chrono::steady_clock::now();
    if (gHeat.last.time_since_epoch().count() != 0 && now - gHeat.last < std::chrono::seconds(1)) return;
    gHeat.last = now;
    if (!gHeat.mgr) gHeat.mgr = AThermal_acquireManager();
    if (!gHeat.mgr) return;
    // API 31: looked up at run time (minSdk 30).
    using HeadroomFn = float (*)(AThermalManager*, int);
    static const auto headroomFn = reinterpret_cast<HeadroomFn>(dlsym(RTLD_DEFAULT, "AThermal_getThermalHeadroom"));
    gHeat.status = static_cast<int>(AThermal_getCurrentThermalStatus(gHeat.mgr));
    const float h = headroomFn ? headroomFn(gHeat.mgr, 10) : NAN; // NaN: unsupported / asked too often
    gHeat.headroom = std::isfinite(h) ? h : -1.0f;
    int level;
    if (gHeat.status >= ATHERMAL_STATUS_SEVERE) level = 3;
    else if (gHeat.headroom >= 0.0f)
        level = gHeat.headroom >= 0.9f ? 2 : (gHeat.headroom >= 0.8f || (gHeat.level >= 1 && gHeat.headroom >= 0.75f) ? 1 : 0);
    else level = gHeat.status >= ATHERMAL_STATUS_MODERATE ? 2 : (gHeat.status >= ATHERMAL_STATUS_LIGHT ? 1 : 0);
    if (level != gHeat.level)
        vesperLog(ANDROID_LOG_INFO, "Vesper", "Heat: status %d, forecast headroom %.2f -> level %d (was %d)",
                  gHeat.status, gHeat.headroom, level, gHeat.level);
    gHeat.level = level;
    if (gGpu) gGpu->setThermalLevel(level, gHeat.headroom);
}

EXPORT int32_t vesper_get_status(char* out, int32_t maxLen) {
    pollHeat();
    RecorderStatus r = gRecorder ? gRecorder->status() : RecorderStatus{};
    int ow, oh, rw, rh;
    double kelvin, tint, fps;
    long long drops, expNs;
    int iso, afState;
    bool awbAuto, profileActive;
    float focusD, face[4];
    std::string calSaved, sweepResult, sweepError;
    {
        std::lock_guard<std::mutex> lk(gSweep.mutex);
        sweepResult = gSweep.resultPath;
        sweepError = gSweep.error;
    }
    bool focusSearching, focusLocked;
    {
        std::lock_guard<std::mutex> lk(gFocusMutex);
        focusSearching = gFocus.active();
        focusLocked = gFocusLocked;
    }
    {
        std::lock_guard<std::mutex> lk(gStateMutex);
        outputSize(gSettings, ow, oh);
        kelvin = gSettings.color.kelvin;
        tint = gSettings.color.tint;
        rw = gRawW;
        rh = gRawH;
        fps = gMeasuredFps;
        drops = gCameraDrops;
        expNs = gMeter.exposureNs;
        iso = gMeter.iso;
        awbAuto = gSettings.awbAuto;
        calSaved = gCalibrationSaved;
        profileActive = gProfileEnabled && gProfile.count > 0;
        afState = gGeom.afState;
        focusD = gGeom.focusDiopters;
        std::copy(gGeom.faceNorm, gGeom.faceNorm + 4, face);
    }
    std::string calResult, calError, calStage;
    {
        std::lock_guard<std::mutex> lk(gCal.mutex);
        calResult = gCal.result;
        calError = gCal.error;
        calStage = gCal.stage;
    }
    const VulkanEngine::AiStats ai = gGpu ? gGpu->aiStats() : VulkanEngine::AiStats{};
    char buf[4096];
    std::snprintf(buf, sizeof(buf),
                  "{\"streaming\":%s,\"fps\":%.2f,\"raw\":[%d,%d],\"output\":[%d,%d],\"cameraDrops\":%lld,"
                  "\"kelvin\":%.0f,\"tint\":%.1f,\"recording\":%s,\"durationMs\":%lld,\"framesEncoded\":%lld,"
                  "\"framesDropped\":%lld,\"thermal\":%d,\"heatLevel\":%d,\"heatHeadroom\":%.2f,\"audio\":%s,\"codec\":\"%s\",\"stopReason\":\"%s\","
                  "\"exposureNs\":%lld,\"iso\":%d,\"awbAuto\":%s,\"afState\":%d,\"focusDiopters\":%.3f,"
                  "\"face\":[%.4f,%.4f,%.4f,%.4f],\"gpuMs\":%.2f,\"alignThrottled\":%s,\"alignReduced\":%s,\"nrThrottled\":%s,\"hqAvailable\":%s,\"hqSupported\":%s,\"calibrationSaved\":\"%s\",\"profileActive\":%s,"
                  "\"focusPulling\":%s,\"exposureRamping\":%s,\"isoSweep\":%.3f,\"isoSweepResult\":\"%s\",\"isoSweepError\":\"%s\",\"focusLocked\":%s,\"gpuOverloaded\":%s,"
                  "\"calSweep\":%.3f,\"calSweepResult\":\"%s\",\"calSweepError\":\"%s\",\"calSweepStage\":\"%s\",\"npuLate\":%llu,"
                  "\"aiNr\":{\"active\":%s,\"used\":%llu,\"late\":%llu,\"ms\":%.1f}}",
                  gCamera && gCamera->isStreaming() ? "true" : "false", fps, rw, rh, ow, oh, drops, kelvin, tint,
                  r.recording ? "true" : "false", static_cast<long long>(r.durationUs / 1000),
                  static_cast<long long>(r.framesEncoded), static_cast<long long>(r.framesDropped), gHeat.status, gHeat.level, static_cast<double>(gHeat.headroom),
                  r.audio ? "true" : "false", jsonEscape(r.codecName).c_str(), jsonEscape(r.stopReason).c_str(), expNs, iso,
                  awbAuto ? "true" : "false", afState, focusD, face[0], face[1], face[2], face[3],
                  gGpu ? gGpu->gpuFrameMs() : 0.0, gGpu && gGpu->alignmentThrottled() ? "true" : "false",
                  gGpu && gGpu->alignmentReduced() ? "true" : "false",
                  gGpu && gGpu->noiseReductionThrottled() ? "true" : "false", gGpu && gGpu->oversamplingAvailable() ? "true" : "false", gGpu && gGpu->oversamplingSupported() ? "true" : "false", jsonEscape(calSaved).c_str(),
                  profileActive ? "true" : "false", focusSearching ? "true" : "false", gExposureRamping ? "true" : "false", static_cast<double>(gSweepProgress.load()), jsonEscape(sweepResult).c_str(), jsonEscape(sweepError).c_str(), focusLocked ? "true" : "false", gGpu && gGpu->overloaded() ? "true" : "false",
                  static_cast<double>(gCalProgress.load()), jsonEscape(calResult).c_str(), jsonEscape(calError).c_str(),
                  jsonEscape(calStage).c_str(),
                  static_cast<unsigned long long>(gGpu ? gGpu->npuLateFrames() : 0),
                  ai.active ? "true" : "false", static_cast<unsigned long long>(ai.used), static_cast<unsigned long long>(ai.late),
                  ai.lastMs);
    return writeString(buf, out, maxLen);
}

EXPORT void vesper_close() {
    stopAudioMonitor();
    {
        std::lock_guard<std::mutex> lk(gFocusMutex);
        gFocusQuit = true;
        gFocus.cancel();
    }
    gFocusCv.notify_all();
    if (gFocusThread.joinable()) gFocusThread.join();
    stopIsoSweep();
    stopCalSweep();
    if (gRecorder) gRecorder->stop("user");
    gImu.requestStop(); // only signals: the video path never waits for the motion file
    if (gCamera) gCamera->closeCamera();
    if (gGpu) gGpu->release();
}

// Display rotation in degrees (90 or 270: the two landscape orientations).
JNIEXPORT void JNICALL Java_com_theawesomeray_vespercine_MainActivity_nativeSetDisplayRotation(JNIEnv*, jobject, jint degrees) {
    if (degrees == 90 || degrees == 270) gDisplayRotation = degrees;
}

// ---- AI noise reduction worker (0.34.0, AiNr.kt: LiteRT on the NPU) ----
// Quad (model input) size of the current camera stream: w << 32 | h, 0 before the first frame.
JNIEXPORT jlong JNICALL Java_com_theawesomeray_vespercine_AiNr_nativeQuadSize(JNIEnv*, jobject) {
    std::lock_guard<std::mutex> lk(gStateMutex);
    if (gRawW <= 0 || gRawH <= 0) return 0;
    return (static_cast<jlong>(gRawW / 2) << 32) | static_cast<jlong>(gRawH / 2);
}

JNIEXPORT void JNICALL Java_com_theawesomeray_vespercine_AiNr_nativeConfigure(
    JNIEnv*, jobject, jfloat strength, jint width, jint height, jfloat inScale, jfloat inZeroPoint, jfloat outScale,
    jfloat outZeroPoint, jfloat grainScale, jfloat hpMax, jfloat zMax, jboolean ready) {
    if (!gGpu) return;
    VulkanEngine::AiNrModel m;
    m.width = width;
    m.height = height;
    m.inScale = inScale;
    m.inZeroPoint = inZeroPoint;
    m.outScale = outScale;
    m.outZeroPoint = outZeroPoint;
    m.grainScale = grainScale;
    m.hpMax = hpMax;
    m.zMax = zMax;
    gGpu->setAiNr(strength, m, ready == JNI_TRUE);
}

// Next frame whose model input is ready, or -1. ids[0] = frame id, ids[1] = buffer generation.
JNIEXPORT jint JNICALL Java_com_theawesomeray_vespercine_AiNr_nativeNextJob(JNIEnv* env, jobject, jint timeoutMs, jlongArray ids) {
    if (!gGpu) return -1;
    uint64_t frameId = 0, generation = 0;
    int slot = gGpu->aiNextJob(timeoutMs, &frameId, &generation);
    if (slot >= 0 && ids && env->GetArrayLength(ids) >= 2) {
        jlong v[2] = {static_cast<jlong>(frameId), static_cast<jlong>(generation)};
        env->SetLongArrayRegion(ids, 0, 2, v);
    }
    return slot;
}

// Model input (which 0) / output (1) of a slot as a direct buffer over GPU memory;
// valid until the generation changes.
JNIEXPORT jobject JNICALL Java_com_theawesomeray_vespercine_AiNr_nativeBuffer(JNIEnv* env, jobject, jint slot, jint which) {
    if (!gGpu) return nullptr;
    size_t bytes = 0;
    void* p = gGpu->aiBuffer(slot, which, &bytes);
    return p ? env->NewDirectByteBuffer(p, static_cast<jlong>(bytes)) : nullptr;
}

JNIEXPORT void JNICALL Java_com_theawesomeray_vespercine_AiNr_nativeJobDone(JNIEnv*, jobject, jint slot, jlong frameId, jdouble ms,
                                                                           jboolean ok) {
    if (gGpu) gGpu->aiJobDone(slot, static_cast<uint64_t>(frameId), ms, ok == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_theawesomeray_vespercine_AiNr_nativeLog(JNIEnv* env, jobject, jstring msg) {
    if (!msg) return;
    const char* c = env->GetStringUTFChars(msg, nullptr);
    vesperLog(ANDROID_LOG_INFO, "Vesper_AiNr", "%s", c);
    env->ReleaseStringUTFChars(msg, c);
}

JNIEXPORT jint JNICALL Java_com_theawesomeray_vespercine_MainActivity_nativeSetViewfinderSurface(JNIEnv* env, jobject, jobject surface) {
    ensureInit();
    ANativeWindow* win = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    if (gGpu) gGpu->setViewfinderWindow(win); // takes its own reference
    if (win) ANativeWindow_release(win);
    return 0;
}

} // extern "C"
